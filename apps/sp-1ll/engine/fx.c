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

uint8_t fx_hs;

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
	return 1.0f - fx_exp2(-LN2_1 / (s * FX_FS));
}

/* One-pole low-pass coefficient for a cutoff of hz. */
static float pole_hz(float hz)
{
	return 1.0f - fx_exp2(-2.0f * PI * LN2_1 * hz / FX_FS);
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
	fc = clampf(fc * fx_exp2(oct), 10.0f, fx_hs ? 10800.0f : 20000.0f);
	float g = fx_tan(PI * fc / FX_FS);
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
	if (fx_hs) { /* the same time at 24 kHz: half the frames */
		c->d1 = 1.0f + 0.5f * (66.0f * c->wow + 48.0f * c->wow * fx_sin1(c->pw) +
				       7.2f * c->wow * fx_sin1(c->pf) + c->nz);
	} else {
		c->d1 = 1.0f + 66.0f * c->wow + 48.0f * c->wow * fx_sin1(c->pw) +
			7.2f * c->wow * fx_sin1(c->pf) + c->nz;
	}
	c->q = 0.0f;
	c->hold_n = 1.0f;
	if (c->crush > 0.0f) { /* bits 16 -> 4, then sample-and-hold 48 kHz -> 2 kHz */
		float bits = c->crush < 0.5f ? 16.0f - 24.0f * c->crush : 4.0f;

		c->q = fx_exp2(bits - 1.0f);
		c->hold_n = c->crush > 0.5f ? fx_exp2(4.5849625f * (c->crush - 0.5f) * 2.0f - (float)fx_hs) : 1.0f;
		c->hold_n = c->hold_n < 1.0f ? 1.0f : c->hold_n;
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
	float o = v - *dcx + (fx_hs ? 0.9974f : 0.9987f) * *dc;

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
	s->hpc = fx_exp2(-2.0f * PI * LN2_1 * 150.0f / FX_FS);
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
	float mod = 6.0f * fx_sin1(s->ph) + s->dr, sc = fx_hs ? 0.5f : 1.0f; /* the delays in samples */
	float a = s->a, ga = s->ga, gb = s->gb, lpc = s->lpc, hpc = s->hpc;
	float hpy = s->hp, hpx = s->hpx, lpa = s->lpa, lpb = s->lpb, mix = s->mix;
	float eh = 0.5f * e, deh = 0.5f * de; /* 0.5 e exactly: the mono sum's halving */
	uint32_t wa = s->wa, wb = s->wb, ka = s->ka, kb = s->kb, ia, ib;
	float ta, tb;
	int16_t *la = s->la, *lb = s->lb;

	rd_pos(SPRING_LA, wa, (SPRING_DA + mod) * sc, &ia, &ta);
	rd_pos(SPRING_LB, wb, (SPRING_DB - mod) * sc, &ib, &tb);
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
	s->burst_left = 240u >> fx_hs;   /* 5 ms */
	s->burst_amp = 0.25f;  /* +12 dB over a -24 dBFS reference */
	s->burst_clip = false;
}

void fx_spring_crash(struct fx_spring *s)
{
	s->burst_left = 960u >> fx_hs;   /* 20 ms */
	s->burst_amp = 0.63f;  /* +20 dB over -24 dBFS, into the soft clipper */
	s->burst_clip = true;
	s->crash_left = 14400u >> fx_hs; /* feedback 0.98 for 300 ms */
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
	float g = fx_tan(PI * fc / FX_FS);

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

/* ---- whammy / harmonizer ---- */

#define SHIFT_W   1440.0f /* the window: 30 ms */
#define SHIFT_D0  3.0f    /* shortest delay: a Hermite read stays behind the write */
#define SHIFT_RUN 48      /* frames written ahead of the reads: 1443 + 47 < the line */

float fx_shift_st(float k)
{
	float v = bip(k) * 24.0f, i = (float)(int)(v + (v < 0.0f ? -0.5f : 0.5f));

	return absf(v - i) < 0.1f ? i : v;
}

int fx_shift_iv2(float k)
{
	static const int8_t iv[7] = {0, 3, 4, 5, 7, 12, -12};
	int z = (int)(k * 7.0f);

	return iv[z > 6 ? 6 : z];
}

void fx_shift_init(struct fx_shift *s)
{
	memset(s, 0, sizeof(*s));
	s->bend = 128.0f / 255.0f;
	s->p[1].ph = 0.25f; /* the 2nd pair's crossfades fall between the 1st's */
}

void fx_shift_set(struct fx_shift *s, float engage)
{
	float tgt = fx_shift_st(s->bend);
	int iv = fx_shift_iv2(s->iv2);

	if (s->e1 == 0.0f || s->glide < 0.004f) { /* engaging: no glide in from 0 */
		s->st = tgt;
	} else {
		s->st += (1.0f - fx_exp2(-LN2_1 * 96.0f / (s->glide * FX_RATE))) * (tgt - s->st);
		s->st = absf(tgt - s->st) < 1e-4f ? tgt : s->st;
	}
	s->p[0].r = fx_exp2(s->st * (1.0f / 12.0f));
	s->p[1].r = fx_exp2((float)iv * (1.0f / 12.0f));
	s->two = iv != 0;
	s->dry = s->mix;
	s->wet = 1.0f - 0.5f * s->mix;
	s->e0 = s->e1;
	s->e1 = engage;
}

/* Saturate to int16 (toward zero): the shifter and granular lines, no feedback through them. */
static inline int16_t sat16(float x)
{
	int32_t v = (int32_t)x;

#if defined(__ARM_FEATURE_SAT)
	return (int16_t)__ssat(v, 16);
#else
	return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
#endif
}

/* 4 frames of int16 stereo (one word each) against Catmull-Rom weights in Q14: exact integer
 * sums, so every target gives the same result (on the M4 a word load and SMLABB / SMLATB).
 */
static inline __attribute__((always_inline)) void tap4(const int16_t *x, const int16_t *w,
						       int32_t *l, int32_t *r)
{
	int32_t sl = 0, sr = 0;

#pragma GCC unroll 4
	for (int k = 0; k < 4; k++) {
		uint32_t v;

		memcpy(&v, x + 2 * k, 4);
		sl += (int32_t)(int16_t)v * w[k];
		sr += ((int32_t)v >> 16) * w[k];
	}
	*l = sl;
	*r = sr;
}

/* One tap pair over m frames into yl / yr, x 16384 (the line holds them already; wi = the
 * frame just written for frame 0). The second tap is W / 2 = 720 frames from the first: the
 * same fraction, so one set of weights serves both. The Hann gains (sin^2, cos^2 of pi ph)
 * come from a rotation started from ph each run, so nothing drifts.
 */
static inline __attribute__((always_inline)) void shift_pair(const struct fx_shift *s,
							     struct fx_shift_pair *p, uint32_t wi,
							     int32_t *yl, int32_t *yr, int m)
{
	/* the window is 30 ms at either rate: 1440 frames at 48 kHz, 720 at 24 */
	float sw = fx_hs ? 0.5f * SHIFT_W : SHIFT_W;
	int half = fx_hs ? 360 : 720;
	float dph = (1.0f - p->r) * (fx_hs ? 2.0f / SHIFT_W : 1.0f / SHIFT_W), ph = p->ph;
	float ca = fx_sin1(dph + 0.25f), sa = fx_sin1(dph);
	float c = fx_sin1(ph + 0.25f), sn = fx_sin1(ph);
	float qb = (float)(wi + FX_SHIFT_LINE) - SHIFT_D0; /* the shortest delay's position */
	const int16_t (*ln)[2] = s->line;

	for (int i = 0; i < m; i++) {
		float c0 = c;

		ph += dph;
		ph = ph >= 1.0f ? ph - 1.0f : ph < 0.0f ? ph + 1.0f : ph;
		c = c * ca - sn * sa;
		sn = sn * ca + c0 * sa;
		float q = qb - ph * sw;
		int ia = (int)q;
		float t = q - (float)ia, t2 = t * t, h = 0.5f * (t2 * t - t2);
		int16_t w[4] = {(int16_t)((0.5f * (t2 - t) - h) * 16384.0f),
				(int16_t)((3.0f * h - t2 + 1.0f) * 16384.0f),
				(int16_t)((0.5f * (t2 + t) - 3.0f * h) * 16384.0f),
				(int16_t)(h * 16384.0f)};
		int32_t al, ar, bl, br, g = (int32_t)((0.5f - 0.5f * c) * 32768.0f);

		qb = qb + 1.0f >= (float)(2 * FX_SHIFT_LINE) - SHIFT_D0 ? qb + 1.0f - FX_SHIFT_LINE
									: qb + 1.0f;
		ia = ia >= FX_SHIFT_LINE ? ia - FX_SHIFT_LINE : ia;
		int ib = ph >= 0.5f ? ia + half : ia - half;

		ib = ib >= FX_SHIFT_LINE ? ib - FX_SHIFT_LINE : ib < 0 ? ib + FX_SHIFT_LINE : ib;
		tap4(ln[ia ? ia - 1 : FX_SHIFT_LINE - 1], w, &al, &ar);
		tap4(ln[ib ? ib - 1 : FX_SHIFT_LINE - 1], w, &bl, &br);
		/* the crossfade in Q15: sums stay far inside int32 (|tap| < 2^30) */
		yl[i] += bl + (int32_t)(((int64_t)(al - bl) * g) >> 15);
		yr[i] += br + (int32_t)(((int64_t)(ar - br) * g) >> 15);
	}
	p->ph = ph;
}

void fx_shift_run(struct fx_shift *s, float *l, float *r, int n)
{
	float inv = 1.0f / (float)n, de = (s->e1 - s->e0) * inv, e = s->e0;
	float dry = s->dry, wet = s->wet * (1.0f / 16384.0f);

	for (int i0 = 0; i0 < n; i0 += SHIFT_RUN) {
		int m = n - i0 < SHIFT_RUN ? n - i0 : SHIFT_RUN;
		int32_t yl[SHIFT_RUN] = {0}, yr[SHIFT_RUN] = {0};
		uint32_t w0 = s->w, w = w0;

		for (int i = 0; i < m; i++) {
			int16_t *x = s->line[w];

			x[0] = sat16(l[i0 + i]);
			x[1] = sat16(r[i0 + i]);
			if (w < 3) { /* mirrored past the end: 4 contiguous reads */
				s->line[FX_SHIFT_LINE + w][0] = x[0];
				s->line[FX_SHIFT_LINE + w][1] = x[1];
			}
			w = w + 1 == FX_SHIFT_LINE ? 0 : w + 1;
		}
		s->w = w;
		shift_pair(s, &s->p[0], w0, yl, yr, m);
		if (s->two) {
			shift_pair(s, &s->p[1], w0, yl, yr, m);
		}
		for (int i = 0; i < m; i++) {
			float xl = l[i0 + i], xr = r[i0 + i];

			e += de;
			l[i0 + i] = xl + e * (dry * xl + wet * (float)yl[i] - xl);
			r[i0 + i] = xr + e * (dry * xr + wet * (float)yr[i] - xr);
		}
	}
}

/* ---- granular ---- */

#define GRAIN_M   100u  /* frames kept clear of the write head and the oldest frame */
#define GRAIN_MIN 240u  /* shortest grain: 5 ms */
#define GRAIN_XF  240.0f /* the recapture's fade-in: 5 ms */

void fx_grain_init(struct fx_grain *g, uint32_t seed)
{
	memset(g, 0, sizeof(*g));
	for (int i = 0; i <= FX_GRAIN_ENV; i++) {
		float u = (float)i * (1.0f / FX_GRAIN_ENV), s = fx_sin1(0.5f * u);
		float d = (fx_exp2(-8.0f * u) - fx_exp2(-8.0f)) / (1.0f - fx_exp2(-8.0f));

		g->tab[0][i] = i ? d : 0.0f; /* percussive: one step up, exponential decay */
		g->tab[1][i] = s * s;        /* Hann */
		g->tab[2][FX_GRAIN_ENV - i] = g->tab[0][i]; /* swell: the percussive reversed */
	}
	g->rng = seed;
	fx_grain_reset(g, false);
}

void fx_grain_reset(struct fx_grain *g, bool mono)
{
	memset(g->buf, 0, sizeof(g->buf));
	memset(g->g, 0, sizeof(g->g));
	g->mono = mono;
	g->n = mono ? FX_GRAIN_WIN : FX_GRAIN_WIN / 2;
	g->w = g->fill = g->next = 0;
	g->frozen = false;
	g->c = (float)(g->n - g->n / 4);
	g->xg = 1.0f;
	g->mw = -1.0f;
	g->env = g->tab[1];
	g->vs = 1.0f;
	g->e0 = g->e1 = 0.0f;
}

bool fx_grain_hann(float warp)
{
	float u = warp * 255.0f;

	return u > 126.5f && u < 128.5f;
}

void fx_grain_set(struct fx_grain *g, float engage)
{
	float speed = (g->speed * 255.0f - 128.0f) * (1.0f / 64.0f);
	float stretch = (g->stretch * 255.0f - 85.0f) * (1.0f / 85.0f);
	float inc = fx_exp2(fx_shift_st(g->pitch) * (1.0f / 12.0f)) / (g->vs > 0.25f ? g->vs : 0.25f);
	int d = 1 + (int)(g->dens * 3.999f);

	g->rate = speed * stretch;
	g->inc = (uint32_t)(clampf(inc, 0.0625f, 8.0f) * 65536.0f + 0.5f);
	g->len = (uint32_t)(240.0f * fx_exp2(4.0f * g->size));
	g->iv = g->len / (uint32_t)d;
	g->norm = d >= 2 ? 2.0f / (float)d : 1.0f;
	g->spray_f = (uint32_t)(g->spray * 2304.0f);
	if (fx_grain_hann(g->warp)) {
		g->env = g->tab[1];
	} else {
		if (g->mw != g->warp) { /* percussive -> Hann -> swell */
			const float *a = g->warp < 0.5f ? g->tab[0] : g->tab[1];
			const float *b = g->warp < 0.5f ? g->tab[1] : g->tab[2];
			float t = g->warp < 0.5f ? 2.0f * g->warp : 2.0f * g->warp - 1.0f;

			for (int i = 0; i < FX_GRAIN_ENV + 2; i++) {
				g->mt[i] = a[i] + t * (b[i] - a[i]);
			}
			g->mw = g->warp;
		}
		g->env = g->mt;
	}
	g->e0 = g->e1;
	g->e1 = engage;
}

void fx_grain_write(struct fx_grain *g, const float *l, const float *r, int n)
{
	int m = g->fill && (uint32_t)n > g->fill ? (int)g->fill : n;
	int16_t *b = g->buf;
	uint32_t w = g->w, N = g->n;

	for (int i = 0; i < m;) { /* runs up to the wrap */
		int k = m - i < (int)(N - w) ? m - i : (int)(N - w);

		if (g->mono) {
			for (int j = 0; j < k; j++) {
				b[w + j] = sat16(0.5f * (l[i + j] + r[i + j]));
			}
			b[N] = b[0]; /* frame 0 mirrored past the end */
		} else {
			for (int j = 0; j < k; j++) {
				b[2 * (w + j)] = sat16(l[i + j]);
				b[2 * (w + j) + 1] = sat16(r[i + j]);
			}
			b[2 * N] = b[0];
			b[2 * N + 1] = b[1];
		}
		i += k;
		w = w + k == N ? 0 : w + k;
	}
	g->w = w;
	if (g->fill) {
		g->fill -= (uint32_t)m;
		if (!g->fill) { /* complete: freeze; the old grains are done, the new fade in */
			g->frozen = true;
			g->xg = 0.0f;
			g->next = 0;
		}
	}
}

void fx_grain_recap(struct fx_grain *g)
{
	g->fill = g->n; /* from the seam: the old window's oldest frame */
	g->frozen = false;
}

/* u uniform in [-1, 1) from the grains' rng. */
static float grain_u(struct fx_grain *g)
{
	return (float)(fx_rng(&g->rng) >> 8) * (1.0f / 8388608.0f) - 1.0f;
}

/* A grain around the center. It reads len x inc frames; it must stay clear of the write head
 * whether the writer runs or stops (behind it: back >= M + inc len; and the oldest frame:
 * back <= N - M - (1 - inc) len), or during a fill inside the old part ahead of it.
 * A reversed grain reads the same span from its newest frame: behind the head its oldest-frame
 * bound is back <= N - M - len, ahead of a fill ahead >= M + len; so under = 1, k = inc + 1.
 */
static void grain_spawn(struct fx_grain *g)
{
	struct fx_grain_v *v = NULL;
	uint32_t vi = g->inc;
	bool rev = false;

	for (int i = 0; i < FX_GRAIN_N && !v; i++) {
		v = g->g[i].left ? NULL : &g->g[i];
	}
	if (!v) {
		return;
	}
	if (g->tex >> 4 & 3u) { /* pitch scatter: +-0.025 / 0.25 octave, or an octave choice */
		uint32_t ps = g->tex >> 4 & 3u;
		float o = ps == 3 ? (float)(int)(fx_rng(&g->rng) % 3u) - 1.0f
				  : grain_u(g) * (ps == 1 ? 0.025f : 0.25f);
		float f = (float)vi * fx_exp2(o);

		vi = (uint32_t)(clampf(f, 4096.0f, 524288.0f) + 0.5f);
	}
	if (g->tex >> 6) { /* reversed: 1 in 4, 1 in 2, all */
		uint32_t rl = g->tex >> 6;

		rev = rl == 3 || fx_rng(&g->rng) >> 30 < rl;
	}
	float inc = (float)vi * (1.0f / 65536.0f);
	float under = rev ? 1.0f : inc < 1.0f ? 1.0f - inc : 0.0f;
	float k = rev ? inc + 1.0f : inc > 1.0f ? inc : 1.0f;
	uint32_t room = g->fill ? g->fill : g->n, len = g->len;
	float lmax = (float)room - 2.0f * GRAIN_M;

	if (lmax < (float)GRAIN_MIN * k) {
		return;
	}
	len = (float)len * k > lmax ? (uint32_t)(lmax / k) : len;
	float spray = (float)(fx_rng(&g->rng) >> 8) * (1.0f / 16777216.0f) * (float)g->spray_f;
	int32_t N = (int32_t)g->n, s = (int32_t)(g->c - 0.5f * (float)len * inc - spray);
	float lo, hi;
	int32_t x;

	s = s < 0 ? s + N * (1 + (-s) / N) : s;
	s %= N;
	if (g->fill) { /* ahead of the head, inside the old part */
		x = s - (int32_t)g->w;
		lo = (float)GRAIN_M + under * (float)len;
		hi = (float)g->fill - (float)GRAIN_M - inc * (float)len;
	} else {          /* behind the head */
		x = (int32_t)g->w - s;
		lo = (float)GRAIN_M + inc * (float)len;
		hi = (float)N - (float)GRAIN_M - under * (float)len;
	}
	x = x < 0 ? x + N : x;
	x = (float)x < lo ? (int32_t)lo + 1 : (float)x > hi ? (int32_t)hi : x;
	s = g->fill ? (int32_t)g->w + x : (int32_t)g->w - x;
	s = s < 0 ? s + N : s >= N ? s - N : s;
	v->pos = (uint32_t)s << 16;
	if (rev) { /* from the span's last frame: len x inc <= N, so no overflow */
		uint32_t nq = g->n << 16, p = v->pos + (len - 1u) * vi;

		v->pos = p >= nq ? p - nq : p;
	}
	v->inc = vi;
	v->rev = rev;
	v->left = len;
	v->ep = 0.0f;
	v->dep = (float)FX_GRAIN_ENV / (float)len;
	v->gl = v->gr = 1.0f;
	if (g->tex >> 2 & 3u) { /* spread: pan p = s u1, level a = 1 - s u2 / 2; L a(1 - p), R a(1 + p) */
		uint32_t sl = g->tex >> 2 & 3u;
		float sp = sl == 3 ? 1.0f : 0.25f * (float)sl, p = sp * grain_u(g);
		float a = 1.0f - 0.25f * sp * (grain_u(g) + 1.0f);

		v->gl = a * (1.0f - p);
		v->gr = a * (1.0f + p);
	}
}

static inline float env_at(const float *t, float ep)
{
	int ie = (int)ep;

	return t[ie] + (ep - (float)ie) * (t[ie + 1] - t[ie]);
}

/* Grain v over m frames into wl (and wr: stereo), in runs of up to 16 frames between the
 * window's wraps: the envelope is linear over a run (from the table at both ends), the read
 * interpolates in integers (Q15 fraction), one float conversion per channel.
 */
static inline __attribute__((always_inline)) void grain_seg(const struct fx_grain *g,
							    struct fx_grain_v *v, float *wl, float *wr,
							    int m, bool st, bool sp)
{
	static const float rk[17] = {0.0f, 1.0f, 1.0f / 2, 1.0f / 3, 1.0f / 4, 1.0f / 5, 1.0f / 6,
				     1.0f / 7, 1.0f / 8, 1.0f / 9, 1.0f / 10, 1.0f / 11, 1.0f / 12,
				     1.0f / 13, 1.0f / 14, 1.0f / 15, 1.0f / 16};
	const int16_t *b = g->buf;
	const float *t = g->env;
	uint32_t nq = g->n << 16, pos = v->pos, inc = v->inc, step = v->rev ? 0u - inc : inc;
	float ep = v->ep, dep = v->dep, gl = v->gl, gr = v->gr;

	while (m > 0) { /* frames before the wrap (reversed: before it passes frame 0) */
		int k = v->rev ? (int)(pos / inc) + 1 : (int)((nq - pos + inc - 1) / inc);

		k = k < m ? k : m;
		k = k < 16 ? k : 16;
		float ep1 = ep + dep * (float)k, en = env_at(t, ep), den = (env_at(t, ep1) - en) * rk[k];
		float el = en * gl, del = den * gl, er = en * gr, der = den * gr; /* gains 1: exact */

		for (int j = 0; j < k; j++) {
			uint32_t ix = pos >> 16, v0, v1;
			int32_t fq = (int32_t)(pos >> 1 & 0x7FFFu);

			if (st) {
				memcpy(&v0, b + 2 * ix, 4);
				memcpy(&v1, b + 2 * ix + 2, 4);
				int32_t l0 = (int16_t)v0, l1 = (int16_t)v1;
				int32_t r0 = (int32_t)v0 >> 16, r1 = (int32_t)v1 >> 16;

				wl[j] += el * (float)(l0 + ((l1 - l0) * fq >> 15));
				wr[j] += er * (float)(r0 + ((r1 - r0) * fq >> 15));
				er += der;
			} else {
				memcpy(&v0, b + ix, 4);
				int32_t x0 = (int16_t)v0, x1 = (int32_t)v0 >> 16;
				float x = (float)(x0 + ((x1 - x0) * fq >> 15));

				wl[j] += el * x;
				if (sp) { /* a mono window spread to stereo */
					wr[j] += er * x;
					er += der;
				}
			}
			el += del;
			pos += step;
		}
		ep = ep1;
		pos = pos >= nq ? (v->rev ? pos + nq : pos - nq) : pos;
		wl += k;
		wr += k;
		m -= k;
	}
	v->pos = pos;
	v->ep = ep;
}

static inline __attribute__((always_inline)) void grain_loop(struct fx_grain *g, float *l,
							     float *r, int n, bool st, bool sp)
{
	float wl[96] = {0}, wr[96] = {0}; /* n <= 96: the engine's block */
	float inv = 1.0f / (float)n, de = (g->e1 - g->e0) * inv, e = g->e0, gn = g->norm;

	for (int i = 0; i < n;) {
		if (!g->next) {
			grain_spawn(g);
			g->next = g->iv ? g->iv : 1;
			if (g->tex & 3u) { /* timing jitter: iv (1 + j u), j = 1/4, 1/2, 1 */
				uint32_t jl = g->tex & 3u;
				float j = jl == 3 ? 1.0f : 0.25f * (float)jl;
				int32_t nx = (int32_t)g->next + (int32_t)(j * (float)g->next * grain_u(g));

				g->next = nx < 1 ? 1u : (uint32_t)nx;
			}
		}
		int seg = n - i < (int)g->next ? n - i : (int)g->next;

		for (int k = 0; k < FX_GRAIN_N; k++) {
			struct fx_grain_v *v = &g->g[k];
			int m = v->left < (uint32_t)seg ? (int)v->left : seg;

			if (m) {
				grain_seg(g, v, wl + i, wr + i, m, st, sp);
				v->left -= (uint32_t)m;
			}
		}
		i += seg;
		g->next -= (uint32_t)seg;
	}
	if (g->xg >= 1.0f) {
		for (int i = 0; i < n; i++) {
			float yl = gn * wl[i], yr = gn * (st || sp ? wr[i] : wl[i]);

			e += de;
			l[i] += e * (yl - l[i]);
			r[i] += e * (yr - r[i]);
		}
	} else {
		float x = g->xg;

		for (int i = 0; i < n; i++) {
			x = x + 1.0f / GRAIN_XF < 1.0f ? x + 1.0f / GRAIN_XF : 1.0f;
			float yl = gn * x * wl[i], yr = gn * x * (st || sp ? wr[i] : wl[i]);

			e += de;
			l[i] += e * (yl - l[i]);
			r[i] += e * (yr - r[i]);
		}
		g->xg = x;
	}
}

void fx_grain_run(struct fx_grain *g, float *l, float *r, int n)
{
	if (!g->mono) {
		grain_loop(g, l, r, n, true, false);
	} else if (g->tex >> 2 & 3u) { /* spread: the mono window's grains to stereo */
		grain_loop(g, l, r, n, false, true);
	} else {
		grain_loop(g, l, r, n, false, false);
	}
	g->c += g->rate * (float)n;
	g->c = g->c >= (float)g->n ? g->c - (float)g->n : g->c < 0.0f ? g->c + (float)g->n : g->c;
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
	float g = fx_tan(PI * clampf(hz, 20.0f, 10000.0f) / FX_FS);

	s->hz = hz;
	s->hs = fx_hs;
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

	if (s->hs != fx_hs) { /* the engine's rate changed: the same frequency, the states kept */
		float st[2][4];

		memcpy(st, s->s, sizeof(st));
		fx_split_set(s, s->xo, s->hz);
		memcpy(s->s, st, sizeof(st));
	}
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
