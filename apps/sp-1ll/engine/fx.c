/*
 * sp-1ll effects (fx.h). Feedback states are flushed to 0 below 1e-12 (int16 scale) at each
 * block end, so no denormal ever reaches the next block; nothing is flushed by the FPU mode.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "fx.h"
#if defined(__ARM_FEATURE_SAT) || defined(__ARM_FEATURE_DSP)
#include <arm_acle.h>
#endif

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
	for (int i = 0; i < 3; i++) {
		f->c0[i] = f->c[i];
		f->c[i] = c[i];
	}
}

bool fx_filter_quiet(const struct fx_filter *f)
{
	return f->c[0] == 1.0f && f->c[1] == 0.0f && f->c[2] == 0.0f && f->c0[0] == 1.0f &&
	       f->c0[1] == 0.0f && f->c0[2] == 0.0f;
}

/* The filter's loop for one output mix shape: ux (x term not 1), ul (lp term), ub (bp term);
 * each specialized copy drops the terms that stay 0 (or 1) over the block. The SVF's v2 is
 * s2 + g v1 (a2 s1 + a3 v3 = g v1): two operations less than the textbook form.
 */
static inline __attribute__((always_inline)) void filt_loop(struct fx_filter *f, float *l, float *r,
							    int n, bool ux, bool ul, bool ub)
{
	float inv = 1.0f / (float)n;
	float dx = (f->c[0] - f->c0[0]) * inv, dl = (f->c[1] - f->c0[1]) * inv,
	      db = (f->c[2] - f->c0[2]) * inv;
	float cx = f->c0[0], cl = f->c0[1], cb = f->c0[2];
	float a1 = f->a1, a2 = f->a2, g = f->g;
	float s1l = f->ic1[0], s2l = f->ic2[0], s1r = f->ic1[1], s2r = f->ic2[1];

	for (int i = 0; i < n; i++) {
		float x = l[i], v1 = a1 * s1l + a2 * (x - s2l), v2 = s2l + g * v1, y;

		cx += ux ? dx : 0.0f;
		cl += ul ? dl : 0.0f;
		cb += ub ? db : 0.0f;
		s1l = 2.0f * v1 - s1l;
		s2l = 2.0f * v2 - s2l;
		y = ux ? cx * x : x;
		y = ul ? y + cl * v2 : y;
		l[i] = ub ? y + cb * v1 : y;
		x = r[i];
		v1 = a1 * s1r + a2 * (x - s2r);
		v2 = s2r + g * v1;
		s1r = 2.0f * v1 - s1r;
		s2r = 2.0f * v2 - s2r;
		y = ux ? cx * x : x;
		y = ul ? y + cl * v2 : y;
		r[i] = ub ? y + cb * v1 : y;
	}
	f->ic1[0] = s1l;
	f->ic2[0] = s2l;
	f->ic1[1] = s1r;
	f->ic2[1] = s2r;
}

void fx_filter_run(struct fx_filter *f, float *l, float *r, int n)
{
	/* the mix's shape over the block: lp (x, lp), hp (lp, bp), scoop (bp), mids (x, bp) */
	bool ux = f->c[0] != 1.0f || f->c0[0] != 1.0f, ul = f->c[1] != 0.0f || f->c0[1] != 0.0f,
	     ub = f->c[2] != 0.0f || f->c0[2] != 0.0f;

	switch ((ux ? 4 : 0) | (ul ? 2 : 0) | (ub ? 1 : 0)) {
	case 6:
		filt_loop(f, l, r, n, true, true, false);
		break;
	case 3:
		filt_loop(f, l, r, n, false, true, true);
		break;
	case 1:
		filt_loop(f, l, r, n, false, false, true);
		break;
	case 5:
		filt_loop(f, l, r, n, true, false, true);
		break;
	default:
		filt_loop(f, l, r, n, true, true, true);
		break;
	}
	for (int c = 0; c < 2; c++) {
		flush(&f->ic1[c]);
		flush(&f->ic2[c]);
		f->c0[c] = f->c[c];
	}
	f->c0[2] = f->c[2];
}

/* ---- tape color ---- */

#define COLOR_BIAS   0.15f

static float clip3(float x) /* 1.5 x - 0.5 x^3 on [-1, 1] */
{
	x = clampf(x, -1.0f, 1.0f);
	return x * (1.5f - 0.5f * x * x);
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

/* y (int16 scale) on a grid of q levels per unit: qi = q / 32768, qo = 32768 / q. Rounds to
 * nearest (ties to even) by the 1.5 x 2^23 add: |y qi| stays far below 2^22.
 */
static float quant(float y, float qi, float qo)
{
	float v = y * qi + 12582912.0f;

	return (v - 12582912.0f) * qo;
}

/* One frame of the color chain for one channel up to the crush: the wow line read (linear:
 * the line's own HF loss is tape-like), the biased soft clip, the ~10 Hz DC blocker.
 */
static inline __attribute__((always_inline)) float color_ch(float (*ln)[2], int ch, uint32_t w,
							    uint32_t b, float t, float x, float gi,
							    float go, float bias0, float *dcx, float *dc)
{
	ln[w & (FX_COLOR_LINE - 1u)][ch] = x;
	float x1 = ln[b & (FX_COLOR_LINE - 1)][ch], x2 = ln[(b + 1) & (FX_COLOR_LINE - 1)][ch];
	float v = (clip3((x1 + t * (x2 - x1)) * gi + COLOR_BIAS) - bias0) * go;
	float o = v - *dcx + 0.9987f * *dc;

	*dcx = v;
	*dc = o;
	return o;
}

/* The block for one crush / tone combination (each a specialized copy: no per-frame tests).
 * The tone's tail is flushed at the block end like every other state.
 */
static inline __attribute__((always_inline)) void color_loop(struct fx_color *c, float *l, float *r,
							     int n, bool crush, bool tone)
{
	float inv = 1.0f / (float)n, dd = (c->d1 - c->d0) * inv, de = (c->e1 - c->e0) * inv;
	float d = c->d0, e = c->e0, gi = c->g * (1.0f / 32768.0f), go = c->mk * 32768.0f / c->slope;
	float qi = c->q * (1.0f / 32768.0f), qo = c->q > 0.0f ? 32768.0f / c->q : 0.0f;
	float bias0 = c->bias0, dcxl = c->dcx[0], dcxr = c->dcx[1], dcl = c->dc[0], dcr = c->dc[1];
	float hc = c->hc, hold_n = c->hold_n, hl = c->hl[0], hr = c->hl[1];
	float tc = c->tc, tsl = c->ts[0], tsr = c->ts[1];
	uint32_t w = c->w;

	for (int i = 0; i < n; i++) {
		/* the delay stays 1 .. 125 frames: inside the line, p > 0 */
		float p = (float)(w & (FX_COLOR_LINE - 1)) + (float)FX_COLOR_LINE - (d += dd);
		uint32_t b = (uint32_t)p;
		float t = p - (float)b, xl = l[i], xr = r[i];
		float yl = color_ch(c->line, 0, w, b, t, xl, gi, go, bias0, &dcxl, &dcl);
		float yr = color_ch(c->line, 1, w, b, t, xr, gi, go, bias0, &dcxr, &dcr);

		e += de;
		if (crush) {
			hc += 1.0f;
			if (hc >= hold_n) {
				hc -= hold_n;
				hl = quant(yl, qi, qo);
				hr = quant(yr, qi, qo);
			}
			yl = hl;
			yr = hr;
		}
		if (tone) {
			tsl += tc * (yl - tsl);
			tsr += tc * (yr - tsr);
			yl = tsl;
			yr = tsr;
		}
		l[i] = xl + e * (yl - xl);
		r[i] = xr + e * (yr - xr);
		w++;
	}
	c->w = w;
	c->dcx[0] = dcxl;
	c->dcx[1] = dcxr;
	c->dc[0] = dcl;
	c->dc[1] = dcr;
	c->hc = hc;
	c->hl[0] = hl;
	c->hl[1] = hr;
	c->ts[0] = tsl;
	c->ts[1] = tsr;
}

void fx_color_run(struct fx_color *c, float *l, float *r, int n)
{
	bool crush = c->q > 0.0f, tone = c->tc < 1.0f;

	if (crush && tone) {
		color_loop(c, l, r, n, true, true);
	} else if (crush) {
		color_loop(c, l, r, n, true, false);
	} else if (tone) {
		color_loop(c, l, r, n, false, true);
	} else {
		color_loop(c, l, r, n, false, false);
	}
	for (int ch = 0; ch < 2; ch++) {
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

static inline int16_t to16(float x)
{
	/* toward zero, not rounded: rounding would let the loop hold a +-1 LSB limit cycle; the
	 * loop's level stays far inside int32, so the clamp is on integers (cheaper on the M4)
	 */
	int32_t v = (int32_t)x;

#if defined(__ARM_FEATURE_SAT)
	v = __ssat(v, 16);
	return (int16_t)(v == -32768 ? -32767 : v);
#else
	return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
#endif
}

/* A spring line's read position for this block: the delay is fixed over a block, so the
 * fraction is too and the integer tap steps with the write index. p = w + len - d, one wrap.
 */
static void rd_pos(uint32_t len, uint32_t w, float d, uint32_t *i, float *t)
{
	float p = (float)w + (float)len - d;
	uint32_t k = (uint32_t)p;

	*t = p - (float)k;
	*i = k >= len ? k - len : k;
}

/* The block: kick (burst) and wet-only are fixed over it, so each combination is its own
 * copy. Each line tap's second sample is the next frame's first (the write never reaches the
 * taps: the delay is over 1,700 frames), so a frame reads one int16 per spring.
 */
static inline __attribute__((always_inline)) void spring_loop(struct fx_spring *s, float *l,
							      float *r, int n, bool burst, bool wet)
{
	float inv = 1.0f / (float)n, de = (s->e1 - s->e0) * inv, e = s->e0;
	float mod = 6.0f * fx_sin1(s->ph) + s->dr;
	float a = s->a, ga = s->ga, gb = s->gb, lpc = s->lpc, hpc = s->hpc;
	float hpy = s->hp, hpx = s->hpx, lpa = s->lpa, lpb = s->lpb, mix = s->mix;
	float eh = 0.5f * e, deh = 0.5f * de; /* 0.5 e exactly: the mono sum's halving */
	uint32_t wa = s->wa, wb = s->wb, ka = s->ka, kb = s->kb, ia, ib;
	float ta, tb;
	int16_t *la = s->la, *lb = s->lb;

	rd_pos(SPRING_LA, wa, SPRING_DA + mod, &ia, &ta);
	rd_pos(SPRING_LB, wb, SPRING_DB - mod, &ib, &tb);
	float a0 = la[ia], b0 = lb[ib];
	int ra = (int)ia, rb = (int)ib, xa_w = (int)wa, xb_w = (int)wb; /* last read, next write */

	for (int i = 0; i < n;) {
		/* a run without a wrap of any of the 4 indices: no wrap tests inside */
		int m = n - i;

		ra = ra + 1 == SPRING_LA ? -1 : ra;
		rb = rb + 1 == SPRING_LB ? -1 : rb;
		xa_w = xa_w == SPRING_LA ? 0 : xa_w;
		xb_w = xb_w == SPRING_LB ? 0 : xb_w;
		m = m < SPRING_LA - 1 - ra ? m : SPRING_LA - 1 - ra;
		m = m < SPRING_LB - 1 - rb ? m : SPRING_LB - 1 - rb;
		m = m < SPRING_LA - xa_w ? m : SPRING_LA - xa_w;
		m = m < SPRING_LB - xb_w ? m : SPRING_LB - xb_w;
		const int16_t *pa = la + ra + 1, *pb = lb + rb + 1;
		int16_t *qa = la + xa_w, *qb = lb + xb_w;

		ra += m;
		rb += m;
		xa_w += m;
		xb_w += m;
		for (int end = i + m; i < end; i++) {
			e += de;
			eh += deh;
			float in = (l[i] + r[i]) * eh;

			if (burst && s->burst_left) { /* kick the tank */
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
			float a1 = *pa++, b1 = *pb++;
			float fa = a0 + ta * (a1 - a0), fb = b0 + tb * (b1 - b0);

			a0 = a1;
			b0 = b1;
			float xa = hpy + ga * fa, xb = hpy + gb * fb;
			float *apa = &s->apa[0][ka], *apb = &s->apb[0][kb];

#pragma GCC unroll 6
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
			*qa++ = to16(lpa);
			*qb++ = to16(lpb);
			float wl = 0.7f * fa, wr = 0.7f * fb, em = e * mix;

			if (wet) {
				l[i] = em * wl; /* a let-go fades the tail too: no cut */
				r[i] = em * wr;
			} else {
				l[i] += em * (wl - l[i]);
				r[i] += em * (wr - r[i]);
			}
		}
	}
	wa = (uint32_t)(xa_w == SPRING_LA ? 0 : xa_w);
	wb = (uint32_t)(xb_w == SPRING_LB ? 0 : xb_w);
	s->hp = hpy;
	s->hpx = hpx;
	s->lpa = lpa;
	s->lpb = lpb;
	s->wa = wa;
	s->wb = wb;
	s->ka = ka;
	s->kb = kb;
}

void fx_spring_run(struct fx_spring *s, float *l, float *r, int n)
{
	bool burst = s->burst_left != 0;

	if (s->wet_only) {
		if (burst) {
			spring_loop(s, l, r, n, true, true);
		} else {
			spring_loop(s, l, r, n, false, true);
		}
	} else if (burst) {
		spring_loop(s, l, r, n, true, false);
	} else {
		spring_loop(s, l, r, n, false, false);
	}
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
	w->g = g;
}

/* The follower runs on 16-frame steps, the coefficients' rate: the mean |x| of both channels
 * (x pi / 2: a sine's peak), attack / release for 16 frames.
 */
#define WAH_STEP 16

void fx_wah_run(struct fx_wah *w, float *l, float *r, int n)
{
	float inv = 1.0f / (float)n, de = (w->e1 - w->e0) * inv, e = w->e0;
	float sg = fx_exp2(4.0f * w->sens) * (1.0f / 32768.0f) * (1.5707964f / (2.0f * WAH_STEP));
	float att = 1.0f - fx_pow(1.0f - w->att, (float)WAH_STEP);
	float rel = 1.0f - fx_pow(1.0f - w->rel, (float)WAH_STEP);
	bool lfo = w->mode >= 0.5f;
	float env = w->env, k = w->k, sum = w->sum;
	float s1l = w->ic1[0], s2l = w->ic2[0], s1r = w->ic1[1], s2r = w->ic2[1];

	for (int i0 = 0; i0 < n; i0 += WAH_STEP) {
		if (!lfo) {
			float a = sum * sg;

			env += (a > env ? att : rel) * (a - env);
		}
		wah_coef(w, env);
		float a1 = w->a1, a2 = w->a2, g = w->g;

		sum = 0.0f;
		for (int i = i0; i < i0 + WAH_STEP && i < n; i++) {
			float x = l[i], v1 = a1 * s1l + a2 * (x - s2l), v2 = s2l + g * v1;

			e += de;
			sum += absf(x);
			s1l = 2.0f * v1 - s1l;
			s2l = 2.0f * v2 - s2l;
			l[i] = x + e * (k * v1 - x); /* band-pass, unity peak */
			x = r[i];
			v1 = a1 * s1r + a2 * (x - s2r);
			v2 = s2r + g * v1;
			sum += absf(x);
			s1r = 2.0f * v1 - s1r;
			s2r = 2.0f * v2 - s2r;
			r[i] = x + e * (k * v1 - x);
		}
	}
	w->env = env;
	w->sum = sum;
	w->ic1[0] = s1l;
	w->ic2[0] = s2l;
	w->ic1[1] = s1r;
	w->ic2[1] = s2r;
	for (int c = 0; c < 2; c++) {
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
	float rl = 0.1f + 0.8f * d->rel, irl = 1.0f / rl, env = d->env, g = d->g, depth = d->depth;
	/* the follower runs on 8-frame peaks (coefficients for 8 frames), the gain ramps */
	float att = 1.0f - fx_pow(1.0f - d->att, 8.0f), relc = 1.0f - fx_pow(1.0f - d->relc, 8.0f);

	for (int i = 0; i < n; i += 8) {
		float amt;

		if (key) {
			/* |x| max on the bit patterns: same order as the values (finite), no FPU flags */
			union {
				float f;
				uint32_t u;
			} k, m = {.u = 0};

			for (int j = i; j < i + 8; j++) {
				k.f = key[j];
				k.u &= 0x7fffffffu;
				m.u = k.u > m.u ? k.u : m.u;
			}
			float a = m.f * (1.0f / 32768.0f);
			env += (a > env ? att : relc) * (a - env);
			amt = clampf(env * 8.0f, 0.0f, 1.0f); /* -18 dBFS = full depth */
		} else {
			float x = p - (float)(int)p;

			float u = 1.0f - x * irl;

			amt = x < rl ? u * u : 0.0f; /* pump on the beat */
			p += 8.0f * db;
		}
		e += 8.0f * de;
		float gt = 1.0f - e * depth * amt, dg = (gt - g) * 0.125f;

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
	s->g = g;
	memset(s->s, 0, sizeof(s->s));
}

/* One TPT SVF step: v1 = band-pass, returns v2 = low-pass (s2 + g v1). */
static inline __attribute__((always_inline)) float svf_step(float x, float *s1, float *s2,
							    float a1, float a2, float g, float *v1)
{
	float b = a1 * *s1 + a2 * (x - *s2), v2 = *s2 + g * b;

	*s1 = 2.0f * b - *s1;
	*s2 = 2.0f * v2 - *s2;
	*v1 = b;
	return v2;
}

void fx_split_pre(struct fx_split *s, float *l, float *r, float *cl, float *cr, float b0,
		  float b1, int n)
{
	float db = (b1 - b0) / (float)n;
	float a1 = s->a1, a2 = s->a2, g = s->g, k = s->k, k2 = 2.0f * s->k;

	/* the crossover and the clean path in one pass: clean = lows + (1 - b) highs */
	if (s->xo == FX_XO_LR2) { /* lows: LP; highs: -HP = LP + k BP - x */
		for (int ch = 0; ch < 2; ch++) {
			float *x = ch ? r : l, *c = ch ? cr : cl, s1 = s->s[ch][0], s2 = s->s[ch][1], v1;
			float w = 1.0f - b0;

			for (int i = 0; i < n; i++) {
				float v2 = svf_step(x[i], &s1, &s2, a1, a2, g, &v1), hi = v2 + k * v1 - x[i];

				w -= db;
				x[i] = hi;
				c[i] = v2 + w * hi;
			}
			s->s[ch][0] = s1;
			s->s[ch][1] = s2;
		}
	} else if (s->xo == FX_XO_LR4) { /* lows: LP4; highs: AP2 - LP4 */
		for (int ch = 0; ch < 2; ch++) {
			float *x = ch ? r : l, *c = ch ? cr : cl, v1, u;
			float s1 = s->s[ch][0], s2 = s->s[ch][1], s3 = s->s[ch][2], s4 = s->s[ch][3];
			float w = 1.0f - b0;

			for (int i = 0; i < n; i++) {
				float lp1 = svf_step(x[i], &s1, &s2, a1, a2, g, &v1);
				float lp4 = svf_step(lp1, &s3, &s4, a1, a2, g, &u), hi = x[i] - k2 * v1 - lp4;

				w -= db;
				x[i] = hi;
				c[i] = lp4 + w * hi;
			}
			s->s[ch][0] = s1;
			s->s[ch][1] = s2;
			s->s[ch][2] = s3;
			s->s[ch][3] = s4;
		}
	} else { /* blend: the clean path is x itself, its weight is in the post */
		memcpy(cl, l, sizeof(float) * (size_t)n);
		memcpy(cr, r, sizeof(float) * (size_t)n);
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

	if (d0 == d1 && s->xo) {
		const float *xl = cl - d1, *xr = cr - d1;

		for (int i = 0; i < n; i++) {
			b += db;
			l[i] = xl[i] + b * l[i];
			r[i] = xr[i] + b * r[i];
		}
	} else if (d0 == d1) { /* blend: (1 - b) clean + b dirty */
		const float *xl = cl - d1, *xr = cr - d1;

		for (int i = 0; i < n; i++) {
			b += db;
			l[i] = xl[i] + b * (l[i] - xl[i]);
			r[i] = xr[i] + b * (r[i] - xr[i]);
		}
	} else { /* a new alignment: the taps crossfade over the block */
		float t = 0.0f, dt = 1.0f / (float)n, w = s->xo ? 0.0f : 1.0f;

		for (int i = 0; i < n; i++) {
			float al = cl[i - d0], ar = cr[i - d0];

			b += db;
			t += dt;
			al += t * (cl[i - d1] - al);
			ar += t * (cr[i - d1] - ar);
			l[i] = al + b * l[i] - w * b * al;
			r[i] = ar + b * r[i] - w * b * ar;
		}
	}
	memcpy(s->line[0], cl + n - FX_ALIGN, sizeof(s->line[0]));
	memcpy(s->line[1], cr + n - FX_ALIGN, sizeof(s->line[1]));
	s->d0 = s->d;
}
