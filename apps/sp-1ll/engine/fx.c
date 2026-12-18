/*
 * sp-1ll effects (fx.h). Feedback states are flushed to 0 below 1e-12 (int16 scale) at each
 * block end, so no denormal ever reaches the next block; nothing is flushed by the FPU mode.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "fx.h"

#define TINY  1e-12f
#define LN2_1 1.44269504f /* 1 / ln 2 */
#define PI    3.14159265f

/* ---- math ---- */

static float u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}

static uint32_t f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static float clampf(float x, float lo, float hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

static float absf(float x)
{
	return x < 0.0f ? -x : x;
}

static void flush(float *x)
{
	if (absf(*x) < TINY) {
		*x = 0.0f;
	}
}

float fx_exp2(float x)
{
	if (x < -120.0f) {
		return 0.0f;
	}
	x = x > 120.0f ? 120.0f : x;
	int i = (int)x;

	i -= (float)i > x;
	float f = x - (float)i;
	float p = 1.0f + f * (0.69314718f + f * (0.24022651f + f * (0.05550411f +
		  f * (0.00961813f + f * (0.00133336f + f * 0.00015404f)))));

	return p * u2f((uint32_t)(i + 127) << 23);
}

float fx_log2(float x)
{
	if (!(x > 1e-30f)) {
		return -100.0f;
	}
	uint32_t u = f2u(x);
	int e = (int)(u >> 23 & 0xFFu) - 127;
	float m = u2f((u & 0x7FFFFFu) | 0x3F800000u);

	if (m > 1.41421356f) {
		m *= 0.5f;
		e++;
	}
	float t = (m - 1.0f) / (m + 1.0f), t2 = t * t;

	return (float)e + t * (2.88539008f + t2 * (0.96179669f + t2 * (0.57707801f + t2 * 0.41219858f)));
}

static float tan_poly(float x)
{
	float x2 = x * x;

	return x * (1.0f + x2 * (0.33333333f + x2 * (0.13333333f + x2 * (0.05396825f +
	       x2 * (0.02186949f + x2 * (0.00886324f + x2 * (0.00359213f + x2 * 0.00145583f)))))));
}

float fx_tan(float x)
{
	x = clampf(x, 0.0f, 1.55f);
	return x <= 0.78539816f ? tan_poly(x) : 1.0f / tan_poly(1.57079633f - x);
}

float fx_sin1(float p)
{
	p -= (float)(int)p;
	p += p < 0.0f ? 1.0f : 0.0f;
	float x = p * 4.0f;
	int q = (int)x;
	float r = x - (float)q;

	q &= 3;
	r = q & 1 ? 1.0f - r : r;
	float t = r * 1.5707964f, t2 = t * t;
	float s = t * (1.0f - t2 / 6.0f * (1.0f - t2 / 20.0f * (1.0f - t2 / 42.0f * (1.0f - t2 / 72.0f))));

	return q >= 2 ? -s : s;
}

float fx_pow(float x, float y)
{
	return x <= 0.0f ? 0.0f : fx_exp2(y * fx_log2(x));
}

uint32_t fx_rng(uint32_t *s)
{
	uint32_t x = *s ? *s : 2463534242u;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

/* One-pole coefficient for a time constant of `s` seconds. */
static float pole_t(float s)
{
	return 1.0f - fx_exp2(-LN2_1 / (s * FX_RATE));
}

/* One-pole low-pass coefficient for a cutoff of hz. */
static float pole_hz(float hz)
{
	return 1.0f - fx_exp2(-2.0f * PI * LN2_1 * hz / FX_RATE);
}

/* SVF damping k = 1 / Q for a band of bw octaves (constant-Q band-pass at -3 dB). */
static float k_oct(float bw)
{
	return fx_exp2(0.5f * bw) - fx_exp2(-0.5f * bw);
}

/* A bipolar knob (u8 128 = center = 0) as -1..1. */
static float bip(float k)
{
	float u = k * 255.0f - 128.0f;

	return u < 0.0f ? u / 128.0f : u / 127.0f;
}

/* ---- filter ---- */

void fx_filter_init(struct fx_filter *f)
{
	memset(f, 0, sizeof(*f));
	f->f1 = 128.0f / 255.0f; /* lp / hp: off; scoop / mids set their own center at load */
	f->lfo_r = 0.5f;
	f->sw = 133.0f / 255.0f;  /* scoop width 1 oct */
	f->mix = 1.0f;
	f->c[0] = f->c0[0] = 1.0f;
	f->pmode = 0xFF; /* the first block takes its mode as is */
}

void fx_filter_set(struct fx_filter *f, float lfo, float engage)
{
	float fc, k, cx = 1.0f, cl = 0.0f, cb = 0.0f, w = engage * f->mix;
	float oct = f->lfo_d * 2.0f * fx_sin1(lfo);
	float d = f->dj;

	if (f->mode == FX_SCOOP || f->mode == FX_MIDS) {
		float c0 = 100.0f * fx_exp2(6.3219281f * f->f1); /* 100 Hz .. 8 kHz */
		float bw, m = 0.0f, a = absf(d);

		fc = c0;
		if (f->mode == FX_SCOOP) {
			/* depth: knob 0.02..1 = -30..0 dB, the bottom zone a notch */
			float af = f->f2 < 0.02f ? 0.0f
						: fx_exp2(-30.0f * (1.0f - (f->f2 - 0.02f) / 0.98f) / 6.0206f);
			float A = 1.0f;

			bw = 0.3f * fx_exp2(3.3219281f * f->sw); /* 0.3 .. 3 oct */
			if (d < 0.0f) {
				A = (1.0f - a) * (1.0f - a); /* how much: 0 .. notch at the center */
			} else if (d > 0.0f) {
				A = d < 0.1f ? 1.0f + (af - 1.0f) * d / 0.1f : af;
				fc = d < 0.1f ? 200.0f : 200.0f * fx_exp2(4.6438562f * (d - 0.1f) / 0.9f);
			}
			k = k_oct(bw);
			cb = (A - 1.0f) * k;
		} else {
			float bwn = 3.0f * fx_exp2(-3.3219281f * f->f2); /* 3 .. 0.3 oct */

			bw = bwn;
			if (d < 0.0f) {
				m = a < 0.25f ? a / 0.25f : 1.0f;
				if (a > 0.25f) {
					bw = bwn * fx_exp2(fx_log2(0.3f / bwn) * (a - 0.25f) / 0.75f);
				}
			} else if (d > 0.0f) {
				m = d < 0.1f ? d / 0.1f : 1.0f;
				fc = d < 0.1f ? 200.0f : 200.0f * fx_exp2(4.6438562f * (d - 0.1f) / 0.9f);
			}
			k = k_oct(bw);
			cx = 1.0f - m;
			cb = m * k;
		}
	} else {
		if (d == 0.0f) {
			d = bip(f->f1); /* the node's resting value */
		}
		float a = absf(d);

		k = 1.0f / (0.70710678f * fx_exp2(4.0f * f->f2)); /* Q 0.707 .. 11 */
		if (d <= 0.0f) {
			fc = 20000.0f * fx_exp2(-8.9657843f * a); /* 20 kHz .. 40 Hz */
			cx = 0.0f;
			cl = 1.0f;
		} else {
			fc = 20.0f * fx_exp2(8.9657843f * a); /* 20 Hz .. 10 kHz */
			cl = -1.0f;
			cb = -k;
		}
		w *= a < 0.05f ? a / 0.05f : 1.0f; /* center: exactly dry */
	}
	fc = clampf(fc * fx_exp2(oct), 10.0f, 20000.0f);
	float g = fx_tan(PI * fc / FX_RATE);
	float c[3] = {1.0f + w * (cx - 1.0f), w * cl, w * cb};

	if (f->mode != f->pmode) { /* a mode change glides 20 ms: no step in the states' outputs */
		f->xf = f->pmode == 0xFF ? 0 : 10;
		f->pmode = f->mode;
	}
	if (f->xf) {
		float u = 1.0f / (float)f->xf--;

		g = f->g + u * (g - f->g);
		k = f->k + u * (k - f->k);
		for (int i = 0; i < 3; i++) {
			c[i] = f->c[i] + u * (c[i] - f->c[i]);
		}
	}
	f->g = g;
	f->k = k;
	f->a1 = 1.0f / (1.0f + g * (g + k));
	f->a2 = g * f->a1;
	f->a3 = g * f->a2;
	memcpy(f->c0, f->c, sizeof(f->c));
	memcpy(f->c, c, sizeof(c));
}

bool fx_filter_quiet(const struct fx_filter *f)
{
	return f->c[0] == 1.0f && f->c[1] == 0.0f && f->c[2] == 0.0f && f->c0[0] == 1.0f &&
	       f->c0[1] == 0.0f && f->c0[2] == 0.0f;
}

void fx_filter_run(struct fx_filter *f, float *l, float *r, int n)
{
	float inv = 1.0f / (float)n;
	float dx = (f->c[0] - f->c0[0]) * inv, dl = (f->c[1] - f->c0[1]) * inv,
	      db = (f->c[2] - f->c0[2]) * inv;
	float cx = f->c0[0], cl = f->c0[1], cb = f->c0[2];
	float a1 = f->a1, a2 = f->a2, a3 = f->a3;
	float s1l = f->ic1[0], s2l = f->ic2[0], s1r = f->ic1[1], s2r = f->ic2[1];

	for (int i = 0; i < n; i++) {
		cx += dx;
		cl += dl;
		cb += db;
		float x = l[i], v3 = x - s2l, v1 = a1 * s1l + a2 * v3, v2 = s2l + a2 * s1l + a3 * v3;

		s1l = 2.0f * v1 - s1l;
		s2l = 2.0f * v2 - s2l;
		l[i] = cx * x + cl * v2 + cb * v1;
		x = r[i];
		v3 = x - s2r;
		v1 = a1 * s1r + a2 * v3;
		v2 = s2r + a2 * s1r + a3 * v3;
		s1r = 2.0f * v1 - s1r;
		s2r = 2.0f * v2 - s2r;
		r[i] = cx * x + cl * v2 + cb * v1;
	}
	f->ic1[0] = s1l;
	f->ic2[0] = s2l;
	f->ic1[1] = s1r;
	f->ic2[1] = s2r;
	for (int c = 0; c < 2; c++) {
		flush(&f->ic1[c]);
		flush(&f->ic2[c]);
	}
	memcpy(f->c0, f->c, sizeof(f->c));
}

/* ---- tape color ---- */

#define COLOR_BIAS   0.15f

static float clip3(float x)
{
	x = clampf(x, -1.0f, 1.0f);
	return 1.5f * x * (1.0f - x * x * (1.0f / 3.0f));
}

void fx_color_init(struct fx_color *c, uint32_t seed)
{
	memset(c, 0, sizeof(*c));
	c->tone = 1.0f;
	c->mix = 1.0f;
	c->rng = seed;
	c->d0 = c->d1 = 1.0f;
	c->hold_n = 1.0f;
	c->tc = 1.0f;
}

void fx_color_set(struct fx_color *c, float engage)
{
	float rate = 96.0f / FX_RATE;

	c->g = fx_exp2(4.0f * c->drive);   /* pre-gain 1 .. 16 */
	c->mk = fx_exp2(-2.0f * c->drive); /* make-up 1 / sqrt(pre-gain) */
	c->bias0 = clip3(COLOR_BIAS);
	c->slope = 1.5f * (1.0f - COLOR_BIAS * COLOR_BIAS);
	c->pw += (0.5f + 1.5f * c->wow) * rate; /* wow 0.5 .. 2 Hz, <= 1 ms */
	c->pf += (6.0f + 6.0f * c->wow) * rate; /* flutter 6 .. 12 Hz, <= 0.15 ms */
	c->pw -= (float)(int)c->pw;
	c->pf -= (float)(int)c->pf;
	if ((c->w & 0x3FFu) < 96u) { /* a new noise target every ~21 ms */
		c->nzt = ((float)(fx_rng(&c->rng) >> 8) * (1.0f / 8388608.0f) - 1.0f) * 2.4f * c->wow;
	}
	c->nz += 0.1f * (c->nzt - c->nz);
	c->d0 = c->d1;
	/* the delay's center grows with the wow (1 frame at 0: no comb against the dry signal
	 * while engaging), always past the modulation's reach (57.6 frames at full)
	 */
	c->d1 = 1.0f + 66.0f * c->wow + 48.0f * c->wow * fx_sin1(c->pw) +
		7.2f * c->wow * fx_sin1(c->pf) + c->nz;
	c->q = 0.0f;
	c->hold_n = 1.0f;
	if (c->crush > 0.0f) { /* bits 16 -> 4, then sample-and-hold 48 kHz -> 2 kHz */
		float bits = c->crush < 0.5f ? 16.0f - 24.0f * c->crush : 4.0f;

		c->q = fx_exp2(bits - 1.0f);
		c->hold_n = c->crush > 0.5f ? fx_exp2(4.5849625f * (c->crush - 0.5f) * 2.0f) : 1.0f;
	}
	c->tc = c->tone >= 0.999f ? 1.0f : pole_hz(500.0f * fx_exp2(5.3219281f * c->tone));
	c->e0 = c->e1;
	c->e1 = engage * c->mix;
}

/* y (int16 scale) on a grid of q levels per unit: qi = q / 32768, qo = 32768 / q */
static float quant(float y, float qi, float qo)
{
	float v = y * qi;

	return (float)(int32_t)(v + (v < 0.0f ? -0.5f : 0.5f)) * qo;
}

void fx_color_run(struct fx_color *c, float *l, float *r, int n)
{
	float inv = 1.0f / (float)n, dd = (c->d1 - c->d0) * inv, de = (c->e1 - c->e0) * inv;
	float d = c->d0, e = c->e0, gi = c->g * (1.0f / 32768.0f), go = c->mk * 32768.0f / c->slope;
	float qi = c->q * (1.0f / 32768.0f), qo = c->q > 0.0f ? 32768.0f / c->q : 0.0f;
	float bias0 = c->bias0, dcx[2] = {c->dcx[0], c->dcx[1]}, dc[2] = {c->dc[0], c->dc[1]};
	uint32_t w = c->w;

	for (int i = 0; i < n; i++) {
		float *io[2] = {&l[i], &r[i]};
		/* the delay stays 1 .. 125 frames: inside the line, p > 0 */
		float p = (float)(w & (FX_COLOR_LINE - 1)) + (float)FX_COLOR_LINE - (d += dd);
		uint32_t b = (uint32_t)p;
		float t = p - (float)b, y[2];

		e += de;
		for (int ch = 0; ch < 2; ch++) {
			float *ln = c->line[ch];

			ln[w & (FX_COLOR_LINE - 1u)] = *io[ch];
			float x1 = ln[b & (FX_COLOR_LINE - 1)], x2 = ln[(b + 1) & (FX_COLOR_LINE - 1)];
			float v = x1 + t * (x2 - x1); /* linear: the wow line's own HF loss is tape-like */

			v = (clip3(v * gi + COLOR_BIAS) - bias0) * go;
			float o = v - dcx[ch] + 0.9987f * dc[ch]; /* DC blocker ~10 Hz */

			dcx[ch] = v;
			dc[ch] = o;
			y[ch] = o;
		}
		if (c->q > 0.0f) {
			c->hc += 1.0f;
			if (c->hc >= c->hold_n) {
				c->hc -= c->hold_n;
				c->hl[0] = quant(y[0], qi, qo);
				c->hl[1] = quant(y[1], qi, qo);
			}
			y[0] = c->hl[0];
			y[1] = c->hl[1];
		}
		for (int ch = 0; ch < 2; ch++) {
			if (c->tc < 1.0f) {
				/* +- 1e-18: a decaying tail ends at 0, never in denormals */
				c->ts[ch] += c->tc * (y[ch] - c->ts[ch]) + 1e-18f - 1e-18f;
				y[ch] = c->ts[ch];
			}
			*io[ch] += e * (y[ch] - *io[ch]);
		}
		w++;
	}
	c->w = w;
	for (int ch = 0; ch < 2; ch++) {
		c->dcx[ch] = dcx[ch];
		c->dc[ch] = dc[ch];
		flush(&c->dc[ch]);
		flush(&c->ts[ch]);
	}
}

/* ---- spring ---- */

#define SPRING_LA 1856
#define SPRING_LB 2144
#define SPRING_DA 1776.0f /* 37 ms */
#define SPRING_DB 2064.0f /* 43 ms */

void fx_spring_init(struct fx_spring *s, uint32_t seed_drip, uint32_t seed_kick)
{
	memset(s, 0, sizeof(*s));
	s->decay = 170.0f / 255.0f; /* 2 s */
	s->tone = 149.0f / 255.0f;  /* loop low-pass 4.5 kHz */
	s->disp = 0.5f;
	s->drip = 0.25f;
	s->mix = 1.0f;
	s->drng = seed_drip;
	s->krng = seed_kick;
}

void fx_spring_set(struct fx_spring *s, float engage)
{
	float t60 = 0.5f * fx_exp2(3.0f * s->decay); /* 0.5 .. 4 s */

	s->ga = fx_exp2(-9.9657843f * 0.037f / t60);
	s->gb = fx_exp2(-9.9657843f * 0.043f / t60);
	if (s->crash_left) {
		s->ga = s->gb = 0.98f;
	}
	s->a = 0.35f + 0.4f * s->disp;
	s->lpc = pole_hz(2000.0f * fx_exp2(2.0f * s->tone)); /* 2 .. 8 kHz */
	s->hpc = fx_exp2(-2.0f * PI * LN2_1 * 150.0f / FX_RATE);
	s->ph += 0.7f * 96.0f / FX_RATE;
	s->ph -= (float)(int)s->ph;
	if (!s->drip_left) { /* drip: a random delay offset every ~50 ms */
		s->drt = ((float)(fx_rng(&s->drng) >> 8) * (1.0f / 8388608.0f) - 1.0f) * 48.0f * s->drip;
		s->drip_left = 25;
	}
	s->drip_left--;
	s->dr += 0.08f * (s->drt - s->dr);
	s->e0 = s->e1;
	s->e1 = engage;
}

static inline __attribute__((always_inline)) float rd_line(const int16_t *ln, uint32_t len, uint32_t w, float d)
{
	float p = (float)w + (float)len - d; /* len .. 2 len: one wrap, no divide */
	uint32_t i = (uint32_t)p;
	float t = p - (float)i;

	i -= i >= len ? len : 0;
	float a = ln[i], b = ln[i + 1 == len ? 0 : i + 1];

	return a + t * (b - a);
}

static inline int16_t to16(float x)
{
	/* toward zero, not rounded: rounding would let the loop hold a +-1 LSB limit cycle; the
	 * loop's level stays far inside int32, so the clamp is on integers (cheaper on the M4)
	 */
	int32_t v = (int32_t)x;

	return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
}

void fx_spring_run(struct fx_spring *s, float *l, float *r, int n)
{
	float inv = 1.0f / (float)n, de = (s->e1 - s->e0) * inv, e = s->e0;
	float mod = 6.0f * fx_sin1(s->ph) + s->dr;
	float da = SPRING_DA + mod, db = SPRING_DB - mod;
	float a = s->a, ga = s->ga, gb = s->gb, lpc = s->lpc, hpc = s->hpc;
	float hpy = s->hp, hpx = s->hpx, lpa = s->lpa, lpb = s->lpb, mix = s->mix;
	uint32_t wa = s->wa, wb = s->wb, ka = s->ka, kb = s->kb;

	for (int i = 0; i < n; i++) {
		e += de;
		float in = 0.5f * (l[i] + r[i]) * e;

		if (s->burst_left) { /* kick the tank */
			float z = ((float)(fx_rng(&s->krng) >> 8) * (1.0f / 8388608.0f) - 1.0f) *
				  s->burst_amp * 32767.0f;

			in += z;
			if (s->burst_clip) {
				float u = in * (1.0f / 32768.0f);

				in = u / (1.0f + absf(u)) * 32768.0f;
			}
			s->burst_left--;
		}
		hpy = hpc * (hpy + in - hpx); /* pre-emphasis */
		hpx = in;
		float fa = rd_line(s->la, SPRING_LA, wa, da), fb = rd_line(s->lb, SPRING_LB, wb, db);
		float xa = hpy + ga * fa, xb = hpy + gb * fb;
		float *apa = &s->apa[0][ka], *apb = &s->apb[0][kb];

		for (int j = 0; j < FX_SPRING_AP; j++) { /* dispersion: allpass(z^-K) chains */
			float vk = apa[3 * j], v = xa - a * vk;

			apa[3 * j] = v;
			xa = a * v + vk;
			vk = apb[4 * j];
			v = xb - a * vk;
			apb[4 * j] = v;
			xb = a * v + vk;
		}
		ka = ka == 2 ? 0 : ka + 1;
		kb = (kb + 1) & 3;
		lpa += lpc * (xa - lpa);
		lpb += lpc * (xb - lpb);
		s->la[wa] = to16(lpa);
		s->lb[wb] = to16(lpb);
		wa = wa + 1 == SPRING_LA ? 0 : wa + 1;
		wb = wb + 1 == SPRING_LB ? 0 : wb + 1;
		float wl = 0.7f * fa, wr = 0.7f * fb;

		if (s->wet_only) {
			l[i] = e * mix * wl; /* a let-go fades the tail too: no cut */
			r[i] = e * mix * wr;
		} else {
			l[i] += e * mix * (wl - l[i]);
			r[i] += e * mix * (wr - r[i]);
		}
	}
	s->hp = hpy;
	s->hpx = hpx;
	s->lpa = lpa;
	s->lpb = lpb;
	s->wa = wa;
	s->wb = wb;
	s->ka = ka;
	s->kb = kb;
	/* the bus idles on this: the last frame's level is enough over 50 blocks */
	s->peak = absf(l[n - 1]) + absf(r[n - 1]);
	s->crash_left = s->crash_left > (uint32_t)n ? s->crash_left - (uint32_t)n : 0;
	for (int j = 0; j < FX_SPRING_AP; j++) {
		for (int k = 0; k < 4; k++) {
			flush(&s->apb[j][k]);
			if (k < 3) {
				flush(&s->apa[j][k]);
			}
		}
	}
	flush(&s->lpa);
	flush(&s->lpb);
	flush(&s->hp);
}

void fx_spring_knock(struct fx_spring *s)
{
	s->burst_left = 240;   /* 5 ms */
	s->burst_amp = 0.25f;  /* +12 dB over a -24 dBFS reference */
	s->burst_clip = false;
}

void fx_spring_crash(struct fx_spring *s)
{
	s->burst_left = 960;   /* 20 ms */
	s->burst_amp = 0.63f;  /* +20 dB over -24 dBFS, into the soft clipper */
	s->burst_clip = true;
	s->crash_left = 14400; /* feedback 0.98 for 300 ms */
}

/* ---- auto-wah ---- */

void fx_wah_init(struct fx_wah *w)
{
	memset(w, 0, sizeof(*w));
	w->sens = 0.5f;
	w->range = 0.5f;
	w->q = 0.5f;
	w->mix = 1.0f;
}

void fx_wah_set(struct fx_wah *w, float lfo, float engage)
{
	w->att = pole_t(0.002f);
	w->rel = pole_t(0.05f * fx_exp2(2.5849625f * clampf(w->mode / 0.5f, 0.0f, 1.0f))); /* 50..300 ms */
	w->k = 1.0f / (0.7f * fx_exp2(3.5f * w->q)); /* Q 0.7 .. 8 */
	if (w->mode >= 0.5f) {
		w->env = 0.5f + 0.5f * fx_sin1(lfo); /* synced LFO instead of the follower */
	}
	w->e0 = w->e1;
	w->e1 = engage * w->mix;
}

static void wah_coef(struct fx_wah *w, float e)
{
	float fc = 300.0f * fx_exp2(3.3219281f * w->range * clampf(e, 0.0f, 1.0f));
	float g = fx_tan(PI * fc / FX_RATE);

	w->a1 = 1.0f / (1.0f + g * (g + w->k));
	w->a2 = g * w->a1;
	w->a3 = g * w->a2;
}

void fx_wah_run(struct fx_wah *w, float *l, float *r, int n)
{
	float inv = 1.0f / (float)n, de = (w->e1 - w->e0) * inv, e = w->e0;
	float sg = fx_exp2(4.0f * w->sens) * (1.0f / 32768.0f);
	bool lfo = w->mode >= 0.5f;
	float env = w->env, att = w->att, rel = w->rel, k = w->k;
	float s1[2] = {w->ic1[0], w->ic1[1]}, s2[2] = {w->ic2[0], w->ic2[1]};

	for (int i = 0; i < n; i++) {
		e += de;
		if (!lfo) {
			float a = absf(l[i]) > absf(r[i]) ? absf(l[i]) : absf(r[i]);

			a *= sg;
			env += (a > env ? att : rel) * (a - env);
		}
		if ((w->cnt++ & 15) == 0) { /* coefficients every 16 frames */
			wah_coef(w, env);
		}
		float a1 = w->a1, a2 = w->a2, a3 = w->a3;
		float *io[2] = {&l[i], &r[i]};

		for (int c = 0; c < 2; c++) {
			float x = *io[c], v3 = x - s2[c], v1 = a1 * s1[c] + a2 * v3,
			      v2 = s2[c] + a2 * s1[c] + a3 * v3;

			s1[c] = 2.0f * v1 - s1[c];
			s2[c] = 2.0f * v2 - s2[c];
			*io[c] = x + e * (k * v1 - x); /* band-pass, unity peak */
		}
	}
	w->env = env;
	for (int c = 0; c < 2; c++) {
		w->ic1[c] = s1[c];
		w->ic2[c] = s2[c];
		flush(&w->ic1[c]);
		flush(&w->ic2[c]);
	}
	flush(&w->env);
}

/* ---- duck ---- */

void fx_duck_init(struct fx_duck *d)
{
	memset(d, 0, sizeof(*d));
	d->depth = 0.5f;
	d->rel = 0.3f;
	d->g = 1.0f;
}

void fx_duck_set(struct fx_duck *d, float engage)
{
	d->att = pole_t(0.001f);
	d->relc = pole_t(0.02f * fx_exp2(4.6438562f * d->rel)); /* 20 .. 500 ms */
	d->e0 = d->e1;
	d->e1 = engage;
}

void fx_duck_run(struct fx_duck *d, const float *key, float beat0, float beat1, float *l,
		 float *r, int n)
{
	float inv = 1.0f / (float)n, de = (d->e1 - d->e0) * inv, e = d->e0;
	float b1 = beat1 < beat0 ? beat1 + 1.0f : beat1, db = (b1 - beat0) * inv, p = beat0;
	float rl = 0.1f + 0.8f * d->rel, env = d->env, g = d->g;
	/* the follower runs on 8-frame peaks (coefficients for 8 frames), the gain ramps */
	float att = 1.0f - fx_pow(1.0f - d->att, 8.0f), relc = 1.0f - fx_pow(1.0f - d->relc, 8.0f);

	for (int i = 0; i < n; i += 8) {
		float amt;

		if (key) {
			float a = 0.0f;

			for (int j = i; j < i + 8; j++) {
				a = absf(key[j]) > a ? absf(key[j]) : a;
			}
			a *= 1.0f / 32768.0f;
			env += (a > env ? att : relc) * (a - env);
			amt = clampf(env * 8.0f, 0.0f, 1.0f); /* -18 dBFS = full depth */
		} else {
			float x = p - (float)(int)p;

			amt = x < rl ? (1.0f - x / rl) * (1.0f - x / rl) : 0.0f; /* pump on the beat */
			p += 8.0f * db;
		}
		e += 8.0f * de;
		float gt = 1.0f - e * d->depth * amt, dg = (gt - g) * 0.125f;

		for (int j = i; j < i + 8; j++) {
			g += dg;
			l[j] *= g;
			r[j] *= g;
		}
		g = gt;
	}
	d->env = env;
	d->g = g;
	flush(&d->env);
}

/* ---- split ---- */

void fx_split_init(struct fx_split *s)
{
	memset(s, 0, sizeof(*s));
}

float fx_split_hz(uint8_t v)
{
	return 40.0f * fx_exp2(5.6438562f * (float)v / 255.0f); /* 40 Hz x 50^(v / 255) */
}

void fx_split_set(struct fx_split *s, int xo, float hz)
{
	float g = fx_tan(PI * clampf(hz, 20.0f, 20000.0f) / FX_RATE);

	s->xo = (uint8_t)xo;
	s->k = xo == FX_XO_LR2 ? 2.0f : 1.41421356f; /* Q 0.5 / Butterworth */
	s->a1 = 1.0f / (1.0f + g * (g + s->k));
	s->a2 = g * s->a1;
	s->a3 = g * s->a2;
	memset(s->s, 0, sizeof(s->s));
}

/* One TPT SVF step: v1 = band-pass, returns v2 = low-pass. */
static float svf_step(float x, float *s1, float *s2, float a1, float a2, float a3, float *v1)
{
	float v3 = x - *s2, b = a1 * *s1 + a2 * v3, v2 = *s2 + a2 * *s1 + a3 * v3;

	*s1 = 2.0f * b - *s1;
	*s2 = 2.0f * v2 - *s2;
	*v1 = b;
	return v2;
}

void fx_split_pre(struct fx_split *s, float *l, float *r, float *cl, float *cr, float b0,
		  float b1, int n)
{
	float db = (b1 - b0) / (float)n, w = 1.0f - b0;
	float a1 = s->a1, a2 = s->a2, a3 = s->a3, k = s->k, k2 = 2.0f * s->k;

	if (s->xo == FX_XO_LR2) { /* lows: LP; highs: -HP = LP + k BP - x */
		for (int ch = 0; ch < 2; ch++) {
			float *x = ch ? r : l, *lo = ch ? cr : cl, s1 = s->s[ch][0], s2 = s->s[ch][1], v1;

			for (int i = 0; i < n; i++) {
				float v2 = svf_step(x[i], &s1, &s2, a1, a2, a3, &v1);

				lo[i] = v2;
				x[i] = v2 + k * v1 - x[i];
			}
			s->s[ch][0] = s1;
			s->s[ch][1] = s2;
		}
	} else if (s->xo == FX_XO_LR4) { /* lows: LP4; highs: AP2 - LP4 */
		for (int ch = 0; ch < 2; ch++) {
			float *x = ch ? r : l, *lo = ch ? cr : cl, v1, u;
			float s1 = s->s[ch][0], s2 = s->s[ch][1], s3 = s->s[ch][2], s4 = s->s[ch][3];

			for (int i = 0; i < n; i++) {
				float lp1 = svf_step(x[i], &s1, &s2, a1, a2, a3, &v1);
				float lp4 = svf_step(lp1, &s3, &s4, a1, a2, a3, &u);

				lo[i] = lp4;
				x[i] = x[i] - k2 * v1 - lp4;
			}
			s->s[ch][0] = s1;
			s->s[ch][1] = s2;
			s->s[ch][2] = s3;
			s->s[ch][3] = s4;
		}
	}
	if (s->xo) { /* clean = lows + (1 - b) highs */
		for (int i = 0; i < n; i++) {
			w -= db;
			cl[i] += w * l[i];
			cr[i] += w * r[i];
		}
	} else {
		for (int i = 0; i < n; i++) {
			w -= db;
			cl[i] = w * l[i];
			cr[i] = w * r[i];
		}
	}
	int dm = s->d0 > s->d ? s->d0 : s->d; /* the last block's tail in front, for the taps */

	memcpy(cl - dm, s->line[0] + FX_ALIGN - dm, sizeof(float) * (size_t)dm);
	memcpy(cr - dm, s->line[1] + FX_ALIGN - dm, sizeof(float) * (size_t)dm);
	for (int ch = 0; ch < 2; ch++) {
		for (int j = 0; j < 4; j++) {
			flush(&s->s[ch][j]);
		}
	}
}

void fx_split_post(struct fx_split *s, float *l, float *r, const float *cl, const float *cr,
		   float b0, float b1, int n)
{
	float db = (b1 - b0) / (float)n, b = b0;
	int d0 = s->d0, d1 = s->d;

	if (d0 == d1) {
		const float *xl = cl - d1, *xr = cr - d1;

		for (int i = 0; i < n; i++) {
			b += db;
			l[i] = xl[i] + b * l[i];
			r[i] = xr[i] + b * r[i];
		}
	} else { /* a new alignment: the taps crossfade over the block */
		float t = 0.0f, dt = 1.0f / (float)n;

		for (int i = 0; i < n; i++) {
			float al = cl[i - d0], ar = cr[i - d0];

			b += db;
			t += dt;
			l[i] = al + t * (cl[i - d1] - al) + b * l[i];
			r[i] = ar + t * (cr[i - d1] - ar) + b * r[i];
		}
	}
	memcpy(s->line[0], cl + n - FX_ALIGN, sizeof(s->line[0]));
	memcpy(s->line[1], cr + n - FX_ALIGN, sizeof(s->line[1]));
	s->d0 = s->d;
}
