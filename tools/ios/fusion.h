/*
 * fusion.h: which way the phone is turned, from accelerometer, gyroscope and magnetometer (sweet-sensord). On an iPhone Apple's
 * motion coprocessor does this. No calls outside libm, so that fusiontest.c can run it on a PC.
 *
 * Phone axes as iOS has them: x to the right, y to the top, z out of the screen; accelerometer in g of what pulls (flat: 0 0 -1).
 * Attitude: a quaternion x y z w that turns phone axes into the world's, z up. Its yaw is free (6 axes); the angle to magnetic north
 * comes from a Kalman filter for two things at once: the field in that world (m), and what the phone itself adds, fixed to the
 * phone (b). Turning the phone tells them apart; no special movement is needed, and every turn makes it better.
 */
#include <math.h>
#include <stdbool.h>
#include <string.h>

#define DEG 57.29578

struct fusion {
	double q[4];                    /* 6 axes */
	double rate[3], pull[3];        /* rad/s without bias; accelerometer */
	double bias[3];                 /* the gyroscope's */
	double still[3], sway[3];       /* slow mean and mean square of the gyroscope: is the phone at rest */
	double rest, age;               /* seconds */
	bool up;                        /* there is a first attitude */
	double mag[3];                  /* last raw sample, microtesla */
	double s[6], P[6][6];           /* field in the world, then the phone's own */
	double off;                     /* how long the field has not fitted, s */
	double fit;                     /* smoothed size of the misfit */
	bool north;                     /* s means something */
};

static inline void
fu_matrix(const double *q, double R[3][3])
{
	double x = q[0], y = q[1], z = q[2], w = q[3];
	R[0][0] = 1 - 2 * (y * y + z * z); R[0][1] = 2 * (x * y - z * w); R[0][2] = 2 * (x * z + y * w);
	R[1][0] = 2 * (x * y + z * w); R[1][1] = 1 - 2 * (x * x + z * z); R[1][2] = 2 * (y * z - x * w);
	R[2][0] = 2 * (x * z - y * w); R[2][1] = 2 * (y * z + x * w); R[2][2] = 1 - 2 * (x * x + y * y);
}

static inline void
fu_mul(const double *a, const double *b, double *o)
{
	double r[4] = {
		a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
		a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
		a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
		a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
	};
	double n = 1 / sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
	for (int i = 0; i < 4; i++) {
		o[i] = r[i] * n;
	}
}

/* own: the phone's own field if it is known from before, sure: to how many microtesla */
static inline void
fu_start(struct fusion *f, const double *own, double sure)
{
	memset(f, 0, sizeof(*f));
	f->q[3] = 1;
	for (int i = 0; i < 3; i++) {
		f->P[i][i] = 60 * 60;
		f->P[i + 3][i + 3] = sure * sure;
		f->s[i + 3] = own ? own[i] : 0;
	}
}

static inline void
fu_accel(struct fusion *f, const double *a)
{
	memcpy(f->pull, a, sizeof(f->pull));
	double n = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
	if (!f->up && n > 0.8 && n < 1.2) {
		/* the shortest turn that brings what pulls to straight down */
		double g[3] = { a[0] / n, a[1] / n, a[2] / n }, q[4] = { -g[1], g[0], 0, 1 - g[2] };
		if (q[3] < 1e-6) {
			q[0] = 1;
			q[1] = q[3] = 0;
		}
		static const double one[4] = { 0, 0, 0, 1 };
		fu_mul(q, one, f->q);
		f->up = true;
		f->age = 0;
	}
}

/* w: rad/s, dt: s since the last one */
static inline void
fu_gyro(struct fusion *f, const double *w, double dt)
{
	double R[3][3], e[3] = { 0, 0, 0 }, k, quiet = 0;
	if (!f->up || dt <= 0) {
		return;
	}
	if (dt > 0.1) {
		dt = 0.1;
	}
	f->age += dt;
	/* at rest for a second: what the gyroscope still says is its bias */
	double c = dt / 0.5;
	for (int i = 0; i < 3; i++) {
		double d = w[i] - f->still[i];
		f->still[i] += c * d;
		f->sway[i] += c * (d * d - f->sway[i]);
		quiet += f->sway[i] + (fabs(f->still[i]) > 0.15 ? 1 : 0);
	}
	const double *a = f->pull;
	double n = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
	f->rest = quiet < 3e-4 && fabs(n - 1) < 0.06 ? f->rest + dt : 0;
	fu_matrix(f->q, R);
	double g[3] = { -R[2][0], -R[2][1], -R[2][2] };
	if (n > 0.5) {
		/* the accelerometer counts for less the further it is from 1 g */
		double off = fabs(n - 1), trust = off < 0.02 ? 1 : off < 0.2 ? 1 - (off - 0.02) / 0.18 : 0;
		k = (f->age < 1 ? 4 : 0.6) * trust / n;
		e[0] = k * (a[1] * g[2] - a[2] * g[1]);
		e[1] = k * (a[2] * g[0] - a[0] * g[2]);
		e[2] = k * (a[0] * g[1] - a[1] * g[0]);
	}
	double t[3];
	for (int i = 0; i < 3; i++) {
		if (f->rest > 1) {
			f->bias[i] += dt / 1.0 * (f->still[i] - f->bias[i]);
		} else {
			f->bias[i] -= 0.03 * dt * e[i];
		}
		f->rate[i] = w[i] - f->bias[i];
		t[i] = (f->rate[i] + e[i]) * dt / 2;
	}
	double d[4] = { t[0], t[1], t[2], 1 };
	fu_mul(f->q, d, f->q);
}

/* the magnetometer, microtesla; dt: s since the last one used */
static inline void
fu_mag(struct fusion *f, const double *m, double dt)
{
	double R[3][3], H[3][6], S[3][3], K[6][3], v[3], PH[6][3], I[3][3];
	memcpy(f->mag, m, sizeof(f->mag));
	if (!f->up || f->age < 1 || dt <= 0) {
		return;
	}
	fu_matrix(f->q, R);
	double turn = sqrt(f->rate[0] * f->rate[0] + f->rate[1] * f->rate[1] + f->rate[2] * f->rate[2]);
	if (turn > 6) {
		return;                 /* too quick: the two sensors' times no longer fit */
	}
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			H[i][j] = R[j][i];
			H[i][j + 3] = i == j;
		}
		f->P[i][i] += 0.15 * dt;                /* the free yaw drifts, one walks about */
		f->P[i + 3][i + 3] += 0.0005 * dt;
	}
	double noise = 2 + 9 * turn * turn;             /* time difference times speed */
	for (int i = 0; i < 6; i++) {
		for (int j = 0; j < 3; j++) {
			PH[i][j] = 0;
			for (int k = 0; k < 6; k++) {
				PH[i][j] += f->P[i][k] * H[j][k];
			}
		}
	}
	double fit = 0;
	for (int i = 0; i < 3; i++) {
		v[i] = m[i];
		for (int k = 0; k < 6; k++) {
			v[i] -= H[i][k] * f->s[k];
		}
		fit += v[i] * v[i];
		for (int j = 0; j < 3; j++) {
			S[i][j] = i == j ? noise : 0;
			for (int k = 0; k < 6; k++) {
				S[i][j] += H[i][k] * PH[k][j];
			}
		}
	}
	/* something magnetic near: wait; if it stays, the field here is another one */
	bool odd = f->north && fit > 9 * (S[0][0] + S[1][1] + S[2][2]);
	f->fit += 0.1 * (sqrt(fit) - f->fit);
	if (odd) {
		f->off += dt;
		if (f->off < 3) {
			return;
		}
		for (int i = 0; i < 3; i++) {
			f->P[i][i] += 900;
			f->P[i + 3][i + 3] += 400;
		}
		f->off = 0;
		return;
	}
	f->off = 0;
	double det = S[0][0] * (S[1][1] * S[2][2] - S[1][2] * S[2][1]) - S[0][1] * (S[1][0] * S[2][2] - S[1][2] * S[2][0]) +
	    S[0][2] * (S[1][0] * S[2][1] - S[1][1] * S[2][0]);
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			int a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, d = (i + 2) % 3;
			I[i][j] = (S[a][c] * S[b][d] - S[a][d] * S[b][c]) / det;
		}
	}
	for (int i = 0; i < 6; i++) {
		for (int j = 0; j < 3; j++) {
			K[i][j] = PH[i][0] * I[0][j] + PH[i][1] * I[1][j] + PH[i][2] * I[2][j];
		}
		f->s[i] += K[i][0] * v[0] + K[i][1] * v[1] + K[i][2] * v[2];
	}
	for (int i = 0; i < 6; i++) {
		for (int j = i; j < 6; j++) {
			f->P[i][j] -= K[i][0] * PH[j][0] + K[i][1] * PH[j][1] + K[i][2] * PH[j][2];
			f->P[j][i] = f->P[i][j];
		}
		if (f->P[i][i] < 0.01) {
			f->P[i][i] = 0.01;
		}
	}
	f->north = true;
}

/* how far north may be off, in degrees; 180: not known */
static inline double
fu_sure(const struct fusion *f)
{
	double x = f->s[0], y = f->s[1], h2 = x * x + y * y;
	if (!f->north || h2 < 25) {
		return 180;
	}
	double v = (y * y * f->P[0][0] - 2 * x * y * f->P[0][1] + x * x * f->P[1][1]) / h2;
	double a = atan2(sqrt(v > 0 ? v : 0), sqrt(h2)) * DEG * 2;
	return a < 180 ? a : 180;
}

/* attitude with x to magnetic north; what the phone's top points to in degrees from north by east (upright: its back) */
static inline double
fu_north(const struct fusion *f, double *q)
{
	double a = -atan2(f->s[1], f->s[0]) / 2, R[3][3], z[4] = { 0, 0, sin(a), cos(a) };
	fu_mul(z, f->q, q);
	fu_matrix(q, R);
	double n = R[0][1] - R[0][2] * R[2][1], w = R[1][1] - R[1][2] * R[2][1], h = atan2(-w, n) * DEG;
	return h < 0 ? h + 360 : h;
}
