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
	if (c->noise > 0.0f || c->ng1 > 0.0f) {
		/* the noise: white, as loud as the sound is (its mean level over the block before,
		 * up fast and down over ~30 ms), so it breathes with the sound and ends with it; at
		 * the knob's top about 8 dB under the sound
		 */
		float s = 0.0f, g = c->ng0 = c->ng1, dg;

		for (int i = 0; i < n; i++) {
			s += absf(l[i]) + absf(r[i]);
		}
		s *= c->noise * c->e1 * 0.35f / (float)n;
		c->ng1 += (s > c->ng1 ? 0.5f : 0.06f) * (s - c->ng1);
		flush(&c->ng1);
		dg = (c->ng1 - g) / (float)n;
		for (int i = 0; i < n; i++) {
			uint32_t z = fx_rng(&c->rng);

			g += dg;
			l[i] += g * (float)(int16_t)(z >> 16) * (1.0f / 32768.0f);
			r[i] += g * (float)(int16_t)z * (1.0f / 32768.0f);
		}
	}
}

/* ---- echo-verb ---- */

static const uint16_t verb_ap[FX_VERB_AP] = {73, 167, 277}; /* 6, 14, 23 ms at 12 kHz */
#define VERB_S (73 + 167 + 277) /* the allpasses' share of the line */

void fx_verb_init(struct fx_verb *s)
{
	memset(s, 0, sizeof(*s)); /* mu-law 0 is silence */
	s->decay = 170.0f / 255.0f;
	s->tone = 149.0f / 255.0f;
	s->smear = 0.5f;
	s->time = 160.0f / 255.0f;
	s->mix = 1.0f;
}

void fx_verb_set(struct fx_verb *s, float engage)
{
	float t = 0.06f * fx_exp2(3.07f * s->time) * FX_VERB_RATE - (float)VERB_S; /* 60 .. 504 ms */

	s->dt = (uint16_t)clampf(t, 48.0f, (float)(FX_VERB_LEN - VERB_S));
	s->d = s->d ? s->d : s->dt;
	s->fb = 0.2f + 0.72f * s->decay;
	s->a = 0.7f * s->smear;
	s->lpc = 1.0f - fx_exp2(-9.0647202f * 500.0f * fx_exp2(3.4f * s->tone) / FX_VERB_RATE); /* 0.5 .. 5.3 kHz */
	s->e0 = s->e1;
	s->e1 = engage;
}

/* A value on its way into the line, pulled toward zero by c (under half the smallest mu-law
 * step, 8): the code rounds to the middle of its step, so without this a loop gain over 0.5
 * would hold the last steps forever (-66 dBFS); with it every loop ends in zeros (the send bus
 * idles on that). The allpasses (gain <= 0.7) need 2, the echo's feedback (<= 0.92) 3.5. The
 * price: a tail fades out below about -60 dBFS instead of ringing on.
 * In integers, c2 = 2 c: twice the value (exact) cut to an integer, less c2, halved is the value
 * less c, cut: the code of fx_mu_enc(v - c toward zero), without the float compares.
 */
static inline uint8_t verb_enc2(float v, uint32_t c2)
{
	int32_t s = (int32_t)(v + v);
	uint32_t a = (uint32_t)(s < 0 ? -s : s);

	a = a > c2 ? (a - c2) >> 1 : 0u;
	a = (a > 32635u ? 32635u : a) + 0x84u;
	uint32_t e = 24u - (uint32_t)__builtin_clz(a);

	return (uint8_t)((s < 0 && a > 0x84u ? 0x80u : 0u) | e << 4 | (a >> (e + 3u) & 15u));
}

/* One line sample. The line is one shift register (cell i is line[(w + i) % LEN]; a step moves
 * w back by one): the three allpasses' delays are its first cells, each allpass reading the cell
 * the next one writes, then the echo's delay of d cells. A longer d reads older audio that is
 * still there, so the time glides (a cell every 4 samples, +-25 % of pitch) instead of jumping.
 */
static inline float verb_step(struct fx_verb *s, float in, float *side)
{
	uint8_t *b = s->line;
	uint32_t w = s->w, p = w + VERB_S + s->d - 1u;
	float a = s->a, z = 0.0f;

	p -= p >= FX_VERB_LEN ? FX_VERB_LEN : 0u;
	float out = fx_mu_dec[b[p]]; /* the line clips at full scale: a loud loop saturates */

	s->lp += s->lpc * (out - s->lp);
	/* (the line holds +-32768: an input far past it, a ringing band bank's, is kept in range) */
	float x = clampf(in, -131072.0f, 131072.0f) + s->fb * s->lp;

	w = w ? w - 1u : FX_VERB_LEN - 1u;
	uint32_t at = w;

#pragma GCC unroll 3
	for (int j = 0; j < FX_VERB_AP; j++) {
		uint32_t rd = at + verb_ap[j];

		rd -= rd >= FX_VERB_LEN ? FX_VERB_LEN : 0u;
		z = fx_mu_dec[b[rd]];
		float v = x - a * z;

		b[at] = verb_enc2(v, 4u);
		x = a * v + z;
		at = rd;
	}
	b[at] = verb_enc2(x, 7u);
	s->w = (uint16_t)w;
	if (s->d != s->dt && !(w & 3u)) {
		s->d = (uint16_t)(s->d < s->dt ? s->d + 1 : s->d - 1);
	}
	*side = a * z; /* the last allpass's memory: the smear, out of phase left and right */
	return out;
}

void fx_verb_run(struct fx_verb *s, float *l, float *r, int n)
{
	int R = 4 >> fx_hs; /* engine frames a line sample */
	float inv = 1.0f / (float)n, de = (s->e1 - s->e0) * inv, e = s->e0, mix = s->mix;
	float kin = 0.5f / (float)R, kt = 1.0f / (float)R;
	float yl = s->yl, yr = s->yr;

	for (int i = 0; i + R <= n; i += R) {
		float in = 0.0f, side;

		for (int j = 0; j < R; j++) {
			in += (l[i + j] + r[i + j]) * (e + de * (float)(j + 1));
		}
		float o = 0.8f * verb_step(s, in * kin, &side);
		float nl = o + 0.5f * side, nr = o - 0.5f * side;
		float dl = (nl - yl) * kt, dr = (nr - yr) * kt;

		for (int j = 0; j < R; j++) { /* linear between the line's samples */
			e += de;
			yl += dl;
			yr += dr;
			float em = e * mix;

			if (s->wet_only) {
				l[i + j] = em * yl; /* a let-go fades the tail too: no cut */
				r[i + j] = em * yr;
			} else {
				l[i + j] += em * (yl - l[i + j]);
				r[i + j] += em * (yr - r[i + j]);
			}
		}
		yl = nl;
		yr = nr;
	}
	s->yl = yl;
	s->yr = yr;
	/* the bus idles on this: the last frame's level is enough over 50 blocks */
	s->peak = absf(yl) + absf(yr) + absf(s->lp);
	flush(&s->lp);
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

#define GRAIN_M   100u /* window samples kept clear of the write head and the oldest sample */
#define GRAIN_ENV 64
#define GRAIN_OV  4    /* overlap: a new grain every size / 4 */

/* G.711 mu-law without the line inversion, so a cleared window (0 bytes) is silence. */
#define MU(b) (((b) & 0x80 ? -1.0f : 1.0f) * (float)((((((b) & 15) << 3) + 0x84) << ((b) >> 4 & 7)) - 0x84))
#define MU4(b)  MU(b), MU((b) + 1), MU((b) + 2), MU((b) + 3)
#define MU16(b) MU4(b), MU4((b) + 4), MU4((b) + 8), MU4((b) + 12)
#define MU64(b) MU16(b), MU16((b) + 16), MU16((b) + 32), MU16((b) + 48)
const float fx_mu_dec[256] = {MU64(0), MU64(64), MU64(128), MU64(192)};

/* Hann, sin^2 (pi i / 64), + one pad entry for the interpolation at the end. */
static const float hann[GRAIN_ENV + 2] = {
	0.00000000f, 0.00240764f, 0.00960736f, 0.02152983f, 0.03806023f, 0.05903937f,
	0.08426519f, 0.11349477f, 0.14644661f, 0.18280336f, 0.22221488f, 0.26430163f,
	0.30865828f, 0.35485766f, 0.40245484f, 0.45099143f, 0.50000000f, 0.54900857f,
	0.59754516f, 0.64514234f, 0.69134172f, 0.73569837f, 0.77778512f, 0.81719664f,
	0.85355339f, 0.88650523f, 0.91573481f, 0.94096063f, 0.96193977f, 0.97847017f,
	0.99039264f, 0.99759236f, 1.00000000f, 0.99759236f, 0.99039264f, 0.97847017f,
	0.96193977f, 0.94096063f, 0.91573481f, 0.88650523f, 0.85355339f, 0.81719664f,
	0.77778512f, 0.73569837f, 0.69134172f, 0.64514234f, 0.59754516f, 0.54900857f,
	0.50000000f, 0.45099143f, 0.40245484f, 0.35485766f, 0.30865828f, 0.26430163f,
	0.22221488f, 0.18280336f, 0.14644661f, 0.11349477f, 0.08426519f, 0.05903937f,
	0.03806023f, 0.02152983f, 0.00960736f, 0.00240764f, 0.00000000f, 0.00000000f,
};

void fx_grain_init(struct fx_grain *g, uint32_t seed)
{
	memset(g, 0, sizeof(*g));
	g->rng = seed;
	fx_grain_reset(g);
}

void fx_grain_reset(struct fx_grain *g)
{
	memset(g->buf, 0, sizeof(g->buf));
	memset(g->g, 0, sizeof(g->g));
	g->w = g->fill = g->next = 0;
	g->frozen = g->hold = g->wrote = false;
	g->nfb = 0;
	g->c = (float)(FX_GRAIN_LEN - FX_GRAIN_LEN / 4);
	g->xg = 1.0f;
	g->vs = 1.0f;
	g->ic1 = g->ic2 = g->kz = 0.0f;
	g->e0 = g->e1 = 0.0f;
}

void fx_grain_set(struct fx_grain *g, float engage)
{
	float wr = 24000.0f / FX_FS; /* window samples a frame */
	float sp = clampf(g->spread, 0.0f, 1.0f), mix = clampf(g->mix, 0.0f, 1.0f), t = bip(g->tone);
	float r = fx_exp2(fx_shift_st(g->pitch) * (1.0f / 12.0f)) / (g->vs > 0.25f ? g->vs : 0.25f);

	g->rate = (g->speed * 255.0f - 128.0f) * (1.0f / 64.0f) * wr;
	g->inc = (uint32_t)(clampf(r, 0.0625f, 8.0f) * wr * 65536.0f + 0.5f);
	g->len = (uint32_t)(FX_FS * 0.01f * fx_exp2(6.643856f * clampf(g->size, 0.0f, 1.0f)));
	uint32_t ov = !g->ov ? GRAIN_OV : g->ov > FX_GRAIN_N ? FX_GRAIN_N : g->ov;

	g->iv = g->len / ov;
	/* the overlap's gain: 2 / overlap for grains in phase (spread 0), 1 / sqrt(3 overlap / 8)
	 * once sprayed apart (their powers add), from spread 0.05 on
	 */
	if (ov == GRAIN_OV) {
		g->norm = 0.5f + 0.316f * (sp < 0.05f ? 20.0f * sp : 1.0f);
	} else { /* (one grain alone: its own Hann, no gain) */
		static const float spr[FX_GRAIN_N + 1] = {1.0f, 1.0f, 1.0f, 0.9428f, 0.8165f, 0.7303f, 0.6667f,
							  0.6172f, 0.5774f}; /* 1 / sqrt(3 ov / 8), 1 at most */
		float in = ov > 1 ? 2.0f / (float)ov : 1.0f, out = spr[ov];

		g->norm = in + (out - in) * (sp < 0.05f ? 20.0f * sp : 1.0f);
	}
	g->hold = g->fb >= 0.97f;
	g->fbg = g->hold ? 0.0f : 0.98f * clampf(g->fb, 0.0f, 1.0f);
	if (absf(t) < 0.004f) { /* 128: open */
		g->fm[0] = 1.0f;
		g->fm[1] = g->fm[2] = 0.0f;
	} else { /* low-pass 10 kHz .. 250 Hz, high-pass 30 Hz .. 4 kHz; Q 0.7 .. 2 toward the end */
		float u = absf(t), k = 1.4f - 0.9f * u * u, s = 1.0f - 0.25f * u * u;
		float fc = t < 0.0f ? 250.0f * fx_exp2(5.321928f * (1.0f - u)) : 30.0f * fx_exp2(7.058894f * u);
		float gg = fx_tan(PI * fc * (1.0f / 24000.0f));

		g->a1 = 1.0f / (1.0f + gg * (gg + k));
		g->a2 = gg * g->a1;
		g->a3 = gg * g->a2;
		g->fm[0] = t < 0.0f ? 0.0f : s;
		g->fm[1] = t < 0.0f ? 0.0f : -k * s;
		g->fm[2] = t < 0.0f ? s : -s;
	}
	g->wet = fx_sin1(0.25f * mix);
	g->dry = fx_sin1(0.25f * (1.0f - mix));
	float kp = 0.86f * clampf(g->keep, 0.0f, 1.0f); /* equal power: the window's level stays */

	g->kg = fx_sin1(0.25f * kp);
	g->kin = fx_sin1(0.25f * (1.0f - kp));
	g->e0 = g->e1;
	g->e1 = engage;
}

void fx_grain_write(struct fx_grain *g, const float *l, const float *r, int n)
{
	int m = fx_hs ? n : n / 2; /* 24 kHz: one sample a frame, 48 kHz: a frame pair */
	bool fb = !g->fill;
	uint8_t *b = (uint8_t *)g->buf;
	uint32_t w = g->w;
	int j0 = 0;

	if (g->hold && fb) { /* the freeze hold: the window keeps what it holds */
		g->nfb = 0;
		return;
	}
	m = m > FX_GRAIN_BLK ? FX_GRAIN_BLK : m;
	m = g->fill && (uint32_t)m > g->fill ? (int)g->fill : m;
	if (fb && g->kg > 0.0f) { /* sound on sound: the sample a turn old stays, low-passed (4.6 kHz) */
		float kg = g->kg, kin = g->kin, kz = g->kz;

		for (int j = 0; j < m; j++) {
			float x = fx_hs ? 0.5f * (l[j] + r[j])
					: 0.25f * ((l[2 * j] + l[2 * j + 1]) + (r[2 * j] + r[2 * j + 1]));

			/* the old sample from its code's lower edge: each turn it loses a code at
			 * least, so with no input the window ends in zeros
			 */
			uint8_t c = b[w];
			float d = fx_mu_dec[c], h = (float)(4 << (c >> 4 & 7u));

			kz += 0.7f * ((!(c & 0x7Fu) ? 0.0f : c & 0x80u ? d + h : d - h) - kz);
			x = kin * x + kg * kz + (j < g->nfb ? g->fbk[j] : 0.0f);
			b[w] = fx_mu_enc(32768.0f * clip3(x * (1.0f / 49152.0f)));
			w = w + 1 == FX_GRAIN_LEN ? 0 : w + 1;
		}
		flush(&kz);
		g->kz = kz;
		j0 = m;
	}
	for (int j = j0; j < m; j++) {
		float x = fx_hs ? 0.5f * (l[j] + r[j])
				: 0.25f * ((l[2 * j] + l[2 * j + 1]) + (r[2 * j] + r[2 * j + 1]));

		x = fb && j < g->nfb ? x + g->fbk[j] : x;
		b[w] = fx_mu_enc(32768.0f * clip3(x * (1.0f / 49152.0f))); /* unity gain until it bends */
		w = w + 1 == FX_GRAIN_LEN ? 0 : w + 1;
	}
	b[FX_GRAIN_LEN] = b[0]; /* sample 0 mirrored past the end */
	g->w = w;
	g->nfb = 0;
	g->wrote = m > 0;
	if (g->fill) {
		g->fill -= (uint32_t)m;
		if (!g->fill) { /* complete: freeze; the old grains are done, the new fade in */
			g->frozen = true;
			g->wrote = false;
			g->xg = 0.0f;
			g->next = 0;
		}
	}
}

void fx_grain_recap(struct fx_grain *g)
{
	g->fill = FX_GRAIN_LEN; /* from the seam: the old window's oldest sample */
	g->frozen = false;
}

/* u uniform in [-1, 1) from the grains' rng. */
static float grain_u(struct fx_grain *g)
{
	return (float)(fx_rng(&g->rng) >> 8) * (1.0f / 8388608.0f) - 1.0f;
}

/* The writer runs: it wrote since the last run and nothing stops it now. */
static bool grain_live(const struct fx_grain *g)
{
	return g->wrote && !g->frozen && !g->hold;
}

/* The writer stopped: a forward grain behind the head that would come within M of it before
 * its end ends early, its envelope sped up to close in time.
 */
static void grain_stop(struct fx_grain *g)
{
	for (int k = 0; k < FX_GRAIN_N; k++) {
		struct fx_grain_v *v = &g->g[k];
		uint32_t d = (g->w + FX_GRAIN_LEN - (v->pos >> 16) - 1u) % FX_GRAIN_LEN;
		float step = (float)v->inc * (1.0f / 65536.0f);

		if (v->left && !v->rev && (float)v->left * step > (float)d - (float)GRAIN_M) {
			float f = (float)d > (float)GRAIN_M ? ((float)d - (float)GRAIN_M) / step : 1.0f;
			uint32_t nl = f > 1.0f ? (uint32_t)f : 1u;

			v->left = nl;
			v->dep = ((float)GRAIN_ENV - v->ep) / (float)nl;
		}
	}
}

/* A grain around the center. Over its len frames it reads a span S = len x step and the writer
 * writes W = len x wr (if it runs); x is the span's oldest sample's distance from the head.
 * Behind the head: x <= N - M - U, U = W - S if the writer outruns a forward grain (else 0),
 * W for a reversed one (it reads from its newest sample); x >= M + S with the writer stopped,
 * M + R + (S - W if > 0) while it runs (forward; R = 10 ms of travel, grain_stop's reserve).
 * During a fill, ahead of the head inside the old part: x >= M + U, x <= fill - M - S.
 */
static void grain_spawn(struct fx_grain *g, float cn)
{
	struct fx_grain_v *v = NULL;
	uint32_t vi = g->inc;
	float sp = g->spread, o = 0.0f;
	bool rev = false, sc = false;

	for (int i = 0; i < FX_GRAIN_N && !v; i++) {
		v = g->g[i].left ? NULL : &g->g[i];
	}
	if (!v) {
		return;
	}
	if (sp > 0.4f) { /* pitch scatter up to +-0.6 st; the shimmer: up to 40 % an octave up */
		o = grain_u(g) * (sp - 0.4f) * (1.0f / 12.0f);
		o += sp > 0.8f && (float)(fx_rng(&g->rng) >> 8) < (sp - 0.8f) * 2.0f * 16777216.0f ? 1.0f : 0.0f;
		sc = true;
	}
	if (g->tex >> 4 & 3u) { /* texture scatter: +-0.025 / 0.25 octave, or an octave choice */
		uint32_t ps = g->tex >> 4 & 3u;

		o += ps == 3 ? (float)(int)(fx_rng(&g->rng) % 3u) - 1.0f
			     : grain_u(g) * (ps == 1 ? 0.025f : 0.25f);
		sc = true;
	}
	if (sc) {
		vi = (uint32_t)(clampf((float)vi * fx_exp2(o), 2048.0f, 524288.0f) + 0.5f);
	}
	if (g->tex >> 6) { /* reversed: 1 in 4, 1 in 2, all */
		uint32_t rl = g->tex >> 6;

		rev = rl == 3 || fx_rng(&g->rng) >> 30 < rl;
	}
	if (g->poct > 0.0f && (float)(fx_rng(&g->rng) >> 8) < g->poct * 16777216.0f) {
		uint32_t q = fx_rng(&g->rng) >> 30; /* an octave down, a fifth up, an octave up */

		vi = q < 2 ? vi >> 1 : q == 2 ? (uint32_t)(((uint64_t)vi * 98193u) >> 16) : vi << 1;
		vi = vi < 2048u ? 2048u : vi > 524288u ? 524288u : vi;
	}
	if (g->prev > 0.0f && (float)(fx_rng(&g->rng) >> 8) < g->prev * 16777216.0f) {
		rev = true;
	}
	float wr = 24000.0f / FX_FS, step = (float)vi * (1.0f / 65536.0f);
	float k = rev ? step + wr : step > wr ? step : wr;
	uint32_t room = g->fill ? g->fill : FX_GRAIN_LEN, len = g->len;
	float lmax = (float)room - 2.0f * GRAIN_M;

	if (lmax < 0.005f * FX_FS * k) { /* 5 ms at least */
		return;
	}
	len = (float)len * k > lmax ? (uint32_t)(lmax / k) : len;
	float S = (float)len * step, W = (float)len * wr, U = rev ? W : W > S ? W - S : 0.0f;
	float spray = grain_u(g) * sp;
	float s0 = cn - 0.5f * S; /* its start, a fraction kept: grains in phase stay in phase */
	int32_t N = FX_GRAIN_LEN, s = (int32_t)s0 - (s0 < (float)(int32_t)s0), x;
	uint32_t fr = (uint32_t)((s0 - (float)s) * 65536.0f) & 0xFFFFu;
	float lo, hi;

	s = s < 0 ? s + N * (1 + (-s) / N) : s;
	s %= N;
	if (g->fill) {
		x = s - (int32_t)g->w;
		lo = (float)GRAIN_M + U;
		hi = (float)g->fill - (float)GRAIN_M - S;
	} else {
		x = (int32_t)g->w - s;
		lo = !grain_live(g) || rev ? (float)GRAIN_M + S
					   : (float)GRAIN_M + 0.01f * FX_FS * step + (S > W ? S - W : 0.0f);
		hi = (float)N - (float)GRAIN_M - U;
	}
	x = x < 0 ? x + N : x;
	x = (float)x < lo ? (int32_t)lo + 1 : (float)x > hi ? (int32_t)hi : x;
	if (sp > 0.0f) { /* spray: up to the whole room either way, reflected at its ends */
		float y = (float)x + spray * (hi - lo);

		y = y > hi ? hi - (y - hi) : y < lo ? lo + (lo - y) : y;
		x = y < lo ? (int32_t)lo + 1 : y > hi ? (int32_t)hi : (int32_t)y;
	}
	s = g->fill ? (int32_t)g->w + x : (int32_t)g->w - x;
	s = s < 0 ? s + N : s >= N ? s - N : s;
	v->pos = (uint32_t)s << 16 | fr;
	if (rev) { /* from the span's last sample: S <= N, so no overflow */
		uint32_t nq = (uint32_t)FX_GRAIN_LEN << 16, p = v->pos + (len - 1u) * vi;

		v->pos = p >= nq ? p - nq : p;
	}
	v->inc = vi;
	v->rev = rev;
	v->left = len;
	v->ep = 0.0f;
	v->dep = (float)GRAIN_ENV / (float)len;
	v->gl = v->gr = 1.0f;
	if (sp > 0.0f || g->tex >> 2 & 3u) { /* pan p, level a: L, R = a sqrt 2 (cos, sin)(pi / 4 (1 + p)) */
		float p = sp > 0.0f ? sp * grain_u(g) : 0.0f, a = 1.0f;

		if (g->tex >> 2 & 3u) {
			uint32_t sl = g->tex >> 2 & 3u;
			float ts = sl == 3 ? 1.0f : 0.25f * (float)sl;

			p += ts * grain_u(g);
			a = 1.0f - 0.25f * ts * (grain_u(g) + 1.0f);
		}
		float th = 0.125f * (1.0f + clampf(p, -1.0f, 1.0f));

		v->gl = a * 1.41421356f * fx_sin1(0.25f - th);
		v->gr = a * 1.41421356f * fx_sin1(th);
	}
}

static inline float env_at(float ep)
{
	int ie = (int)ep;

	return hann[ie] + (ep - (float)ie) * (hann[ie + 1] - hann[ie]);
}

/* Grain v over m frames into wl, wr, in runs of up to 16 frames between the window's wraps:
 * the envelope is linear over a run (from the table at both ends).
 */
static inline __attribute__((always_inline)) void grain_seg(const uint8_t *b, struct fx_grain_v *v,
							    float *wl, float *wr, int m)
{
	static const float rk[17] = {0.0f, 1.0f, 1.0f / 2, 1.0f / 3, 1.0f / 4, 1.0f / 5, 1.0f / 6,
				     1.0f / 7, 1.0f / 8, 1.0f / 9, 1.0f / 10, 1.0f / 11, 1.0f / 12,
				     1.0f / 13, 1.0f / 14, 1.0f / 15, 1.0f / 16};
	uint32_t nq = (uint32_t)FX_GRAIN_LEN << 16, pos = v->pos, inc = v->inc;
	uint32_t step = v->rev ? 0u - inc : inc;
	float ep = v->ep, dep = v->dep, gl = v->gl, gr = v->gr;

	while (m > 0) { /* frames before the wrap (reversed: before it passes sample 0) */
		int k = v->rev ? (int)(pos / inc) + 1 : (int)((nq - pos + inc - 1) / inc);

		k = k < m ? k : m;
		k = k < 16 ? k : 16;
		float ep1 = ep + dep * (float)k, en = env_at(ep), den = (env_at(ep1) - en) * rk[k];
		float el = en * gl, del = den * gl, er = en * gr, der = den * gr;

		for (int j = 0; j < k; j++) {
			uint32_t ix = pos >> 16;
			float f = (float)(pos & 0xFFFFu) * (1.0f / 65536.0f);
			float x0 = fx_mu_dec[b[ix]], x = x0 + f * (fx_mu_dec[b[ix + 1]] - x0);

			wl[j] += el * x;
			wr[j] += er * x;
			el += del;
			er += der;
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

void fx_grain_run(struct fx_grain *g, float *l, float *r, int n)
{
	float wl[96] = {0}, wr[96] = {0}; /* n <= 96: the engine's block */
	const uint8_t *b = (const uint8_t *)g->buf;
	float sp = g->spread;

	if (!grain_live(g)) {
		grain_stop(g);
	}
	for (int i = 0; i < n;) {
		if (!g->next) {
			grain_spawn(g, g->c + g->rate * (float)i); /* the center at this frame */
			g->next = g->iv ? g->iv : 1;
			/* timing jitter: iv (1 + j u), j = spread / 2 + the texture's 1/4, 1/2, 1 */
			uint32_t jl = g->tex & 3u;
			float j = clampf(0.5f * sp + (jl == 3 ? 1.0f : 0.25f * (float)jl), 0.0f, 1.0f);

			if (j > 0.0f) {
				int32_t nx = (int32_t)g->next + (int32_t)(j * (float)g->next * grain_u(g));

				g->next = nx < 1 ? 1u : (uint32_t)nx;
			}
		}
		int seg = n - i < (int)g->next ? n - i : (int)g->next;

		for (int k = 0; k < FX_GRAIN_N; k++) {
			struct fx_grain_v *v = &g->g[k];
			int m = v->left < (uint32_t)seg ? (int)v->left : seg;

			if (m) {
				grain_seg(b, v, wl + i, wr + i, m);
				v->left -= (uint32_t)m;
			}
		}
		i += seg;
		g->next -= (uint32_t)seg;
	}
	float de = (g->e1 - g->e0) / (float)n, e = g->e0, gn = g->norm, x = g->xg;
	float dx = 1.0f / (0.005f * FX_FS), dry = g->dry, wet = g->wet;

	int i0 = 0;

	if (x >= 1.0f && e == 1.0f && de == 0.0f && !g->tap) {
		/* steady (no recapture fading in, fully engaged, no tap): the same sums, less work */
		for (int i = 0; i < n; i++) {
			float yl = gn * wl[i], yr = gn * wr[i];

			wl[i] = yl + yr;
			l[i] += dry * l[i] + wet * yl - l[i];
			r[i] += dry * r[i] + wet * yr - r[i];
		}
		i0 = n;
	}
	for (int i = i0; i < n; i++) {
		x = x + dx < 1.0f ? x + dx : 1.0f; /* the recapture's fade-in */
		float yl = gn * x * wl[i], yr = gn * x * wr[i];

		wl[i] = yl + yr; /* twice the mono sum, for the feedback */
		e += de;
		if (g->tap) {
			g->tap[i] = 0.5f * e * wet * wl[i];
		}
		l[i] += e * (dry * l[i] + wet * yl - l[i]);
		r[i] += e * (dry * r[i] + wet * yr - r[i]);
	}
	g->xg = x;
	/* the feedback, 24 kHz mono through the SVF, written with the next block's input */
	int m = fx_hs ? n : n / 2;
	float ic1 = g->ic1, ic2 = g->ic2, a1 = g->a1, a2 = g->a2, a3 = g->a3;
	float fg = g->fbg * (1.0f + 0.15f * g->spread); /* the pan's loss in the mono sum */
	float f0 = fg * g->fm[0], f1 = fg * g->fm[1], f2 = fg * g->fm[2], dc = g->dcz;

	m = m > FX_GRAIN_BLK ? FX_GRAIN_BLK : m;
	if (fg == 0.0f) { /* no feedback: nothing to filter (the filter starts from rest when it comes) */
		ic1 = ic2 = dc = 0.0f;
		m = 0; /* (nfb 0: the write adds nothing) */
	}
	for (int j = 0; j < m; j++) {
		float s = fx_hs ? 0.5f * wl[j] : 0.25f * (wl[2 * j] + wl[2 * j + 1]);
		float v3 = s - ic2, v1 = a1 * ic1 + a2 * v3, v2 = ic2 + a2 * ic1 + a3 * v3;

		ic1 = 2.0f * v1 - ic1;
		ic2 = 2.0f * v2 - ic2;
		float y = f0 * s + f1 * v1 + f2 * v2;

		dc += 0.001f * (y - dc); /* (4 Hz) */
		g->fbk[j] = y - dc;
	}
	flush(&ic1);
	flush(&ic2);
	flush(&dc);
	g->dcz = dc;
	g->ic1 = ic1;
	g->ic2 = ic2;
	g->nfb = (uint8_t)m;
	g->wrote = false;
	g->c += g->rate * (float)n;
	g->c = g->c >= (float)FX_GRAIN_LEN ? g->c - (float)FX_GRAIN_LEN : g->c < 0.0f ? g->c + (float)FX_GRAIN_LEN : g->c;
}

/* ---- band bank ---- */

void fx_bank_init(struct fx_bank *b)
{
	memset(b, 0, sizeof(*b));
	b->pitch = b->tone = 0.5f;
	b->decay = 0.6f;
	b->rng = 0x9E3779B9u;
	b->kd = -1.0f; /* coefficients at the first set */
	b->drv = (1u << FX_BANK_N) - 1u;
	for (int k = 0; k < FX_BANK_N; k++) {
		b->fd[k] = FX_BANK_FADE;
	}
	fx_bank_key(b, 0, false, true);
}

void fx_bank_key(struct fx_bank *b, int tonic, bool minor, bool none)
{
	static const int8_t sc[2][7] = {{0, 2, 4, 5, 7, 9, 11}, {0, 2, 3, 5, 7, 8, 10}};
	static const int8_t open[3] = {0, 5, 7};

	b->root = none ? 45 : (uint8_t)((tonic < 6 ? 48 : 36) + tonic);
	for (int k = 0; k < FX_BANK_N; k++) {
		b->st[k] = none ? (int8_t)(open[k % 3] + 12 * (k / 3))
				: (int8_t)(sc[minor][2 * k % 7] + 12 * (2 * k / 7));
	}
	b->kd = -1.0f;
}

void fx_bank_set(struct fx_bank *b, float engage)
{
	float sh = (float)(int)(48.0f * clampf(b->pitch, 0.0f, 1.0f) + 0.5f) - 24.0f;
	float a = 6.0f + 9.5f * clampf(b->decay, 0.0f, 1.0f); /* 1 - r = 2^-a: Q capped at a 2 s ring */
	float r = 1.0f - fx_exp2(-a), g = 0.5f * fx_exp2(-0.5f * a);
	float tilt = 2.0f * clampf(b->tone, 0.0f, 1.0f) - 1.0f;
	float nr = 0.1f * fx_exp2(7.64f * clampf(b->nrate, 0.0f, 1.0f)) * 0.002f; /* a 2 ms block */
	float na = 3.0f * nr > 1.0f ? 1.0f : 3.0f * nr;

	if (sh != b->kp || b->decay != b->kd || b->base != b->kb) {
		for (int k = 0; k < FX_BANK_N; k++) {
			float f = 440.0f * fx_exp2(((float)(b->root + b->st[k]) + sh - 69.0f) * (1.0f / 12.0f) +
						    b->base * (1.0f / 1200.0f));
			float s = fx_sin1(0.5f * clampf(f, 30.0f, 10000.0f) / FX_BANK_RATE);

			float cw = 1.0f - 2.0f * s * s;

			b->c1[k] = 2.0f * r * cw; /* 2 r cos w */
			/* 12 kHz: r^2 and 2 w. A tone there rings (1 + r) 2 cos w less than at 24 kHz */
			b->c1h[k] = 2.0f * r * r * (2.0f * cw * cw - 1.0f);
			b->fh[k] = f < 5000.0f ? (1.0f + r) * 2.0f * cw : 0.0f;
		}
		b->c2 = r * r;
		b->c2h = b->c2 * b->c2;
		b->kp = sh;
		b->kd = b->decay;
		b->kb = b->base;
	}
	b->np += nr;
	if (b->np >= 1.0f) {
		b->np -= 1.0f;
		for (int k = 0; k < FX_BANK_N; k++) {
			b->rng = b->rng * 1664525u + 1013904223u;
			b->nt[k] = (float)(b->rng >> 8) * (1.0f / 16777216.0f);
		}
	}
	for (int k = 0; k < FX_BANK_N; k++) {
		float lv = clampf(1.0f + tilt * ((float)(2 * k) / (float)(FX_BANK_N - 1) - 1.0f), 0.0f, 2.0f);

		b->nz[k] += na * (b->nt[k] - b->nz[k]);
		lv *= 1.0f - b->waves * (0.5f - 0.5f * fx_sin1(b->ph + 0.3f * (float)k));
		lv *= 1.0f - b->noise * b->nz[k];
		b->lv[k] = g * lv;
	}
	b->gm = 2.0f * g;
	b->w0 = b->w1;
	b->w1 = clampf(b->wet, 0.0f, 1.0f) * engage;
}

/* the sum's ceiling: a cubic knee to full scale at 1.5 times it */
static inline float bank_clip(float x)
{
	x = clampf(x * (1.0f / 24000.0f), -1.5f, 1.5f);
	return 24000.0f * (x - x * x * x * (1.0f / 6.75f));
}

/* The bands' states to the other rate, as a ringing band's would be there (its input left out:
 * small beside its state). 24 kHz holds y[n], y[n - 1]; 12 kHz y[n], y[n - 2], over fh.
 */
static void bank_rate(struct fx_bank *b, bool half)
{
	for (int k = 0; k < FX_BANK_N; k++) {
		float y1 = b->y[k][0], y2 = b->y[k][1], F = b->fh[k];

		if (F == 0.0f) {
			y1 = y2 = 0.0f;
		} else if (half) {
			y2 = (b->c1[k] * y2 - y1) / (b->c2 * F);
			y1 /= F;
		} else {
			y1 *= F;
			y2 = (y1 + b->c2 * F * y2) / b->c1[k];
		}
		b->y[k][0] = y1;
		b->y[k][1] = y2;
	}
	b->half = half;
}

void fx_bank_shed(struct fx_bank *b, bool half, int bands)
{
	const uint16_t all = (1u << FX_BANK_N) - 1u;

	if (half != b->half) {
		bank_rate(b, half);
	}
	if (__builtin_popcount(b->drv) < bands) {
		b->drv = all;
	}
	while (__builtin_popcount(b->drv) > bands) {
		int low = -1;
		float least = 0.0f;

		for (int k = 0; k < FX_BANK_N; k++) {
			float a = b->lv[k] * (absf(b->y[k][0]) + absf(b->y[k][1])) * (b->half ? b->fh[k] : 1.0f);

			if (b->drv >> k & 1u && (low < 0 || a < least)) {
				low = k;
				least = a;
			}
		}
		b->drv &= (uint16_t)~(1u << low);
		if (b->y[low][0] == 0.0f && b->y[low][1] == 0.0f) {
			b->fd[low] = 0; /* silent: nothing to fade */
		}
	}
}

void fx_bank_run(struct fx_bank *b, float *l, float *r, int n)
{
	float x[48], acc[2][48] = {{0}};
	int m = fx_hs ? n : n / 2;
	float pk = 0.0f;

	m = m > 48 ? 48 : m;
	for (int j = 0; j < m; j++) {
		x[j] = fx_hs ? b->in[j] : 0.5f * (b->in[2 * j] + b->in[2 * j + 1]);
	}
	int mh = b->half ? m / 2 : m;

	for (int j = 0; b->half && j < mh; j++) {
		x[j] = 0.5f * (x[2 * j] + x[2 * j + 1]);
	}
	b->live = 0;
	for (int k = 0; k < FX_BANK_N; k++) {
		float y1 = b->y[k][0], y2 = b->y[k][1], c1 = b->c1[k], c2 = b->c2, lv = b->lv[k];
		float *o = acc[k & 1];
		b->fd[k] = b->drv >> k & 1u ? FX_BANK_FADE : (uint8_t)(b->fd[k] ? b->fd[k] - 1 : 0);
		/* let go and faded out; no such band at 12 kHz */
		if (!b->fd[k] || (b->half && b->fh[k] == 0.0f)) {
			b->y[k][0] = b->y[k][1] = 0.0f;
			continue;
		}
		lv *= (float)b->fd[k] * (1.0f / FX_BANK_FADE);
		b->live++;
		if (b->half) {
			c1 = b->c1h[k];
			c2 = b->c2h;
			lv *= b->fh[k];
			for (int j = 0; j < mh; j++) {
				float y = x[j] + c1 * y1 - c2 * y2;

				o[j] += lv * (y - y1); /* (y1: two 24 kHz samples back, as y2 is there) */
				y2 = y1;
				y1 = y;
			}
		} else {
			for (int j = 0; j < m; j++) {
				float y = x[j] + c1 * y1 - c2 * y2;

				o[j] += lv * (y - y2);
				y2 = y1;
				y1 = y;
			}
		}
		if (absf(y1) < TINY && absf(y2) < TINY) { /* both, or neither: one alone is a kick */
			y1 = y2 = 0.0f;
		}
		b->y[k][0] = y1;
		b->y[k][1] = y2;
		pk = absf(y1) > pk ? absf(y1) : pk;
		pk = absf(y2) > pk ? absf(y2) : pk;
	}
	b->peak = pk;
	for (int c = 0; c < 2; c++) { /* 12 kHz: straight lines between the sums' samples */
		float *a = acc[c];

		for (int j = mh - 1; b->half && j >= 0; j--) {
			float was = j ? a[j - 1] : b->oa[c];

			a[2 * j + 1] = a[j];
			a[2 * j] = 0.5f * (was + a[j]);
		}
		b->oa[c] = m ? a[m - 1] : b->oa[c];
	}
	float w = b->w0, dw = (b->w1 - b->w0) / (float)n, pl = b->ox[0], pr = b->ox[1];

	for (int j = 0; j < m; j++) {
		float bl = bank_clip(acc[0][j] + 0.4f * acc[1][j]), br = bank_clip(acc[1][j] + 0.4f * acc[0][j]);

		if (fx_hs) {
			w += dw;
			l[j] += w * (bl - b->in[j]);
			r[j] += w * (br - b->in[j]);
		} else { /* 48 kHz: the 24 kHz sum, straight lines between its samples */
			w += dw;
			l[2 * j] += w * (0.5f * (pl + bl) - b->in[2 * j]);
			r[2 * j] += w * (0.5f * (pr + br) - b->in[2 * j]);
			w += dw;
			l[2 * j + 1] += w * (bl - b->in[2 * j + 1]);
			r[2 * j + 1] += w * (br - b->in[2 * j + 1]);
		}
		pl = bl;
		pr = br;
	}
	b->ox[0] = pl;
	b->ox[1] = pr;
}

void fx_bank_rest(struct fx_bank *b)
{
	memset(b->y, 0, sizeof(b->y));
	b->ox[0] = b->ox[1] = b->peak = 0.0f;
	b->live = 0; /* (nothing fading: it starts with its driven bands) */
	for (int k = 0; k < FX_BANK_N; k++) {
		b->fd[k] = b->drv >> k & 1u ? b->fd[k] : 0;
	}
}

bool fx_bank_quiet(struct fx_bank *b)
{
	/* (a band's output: its level x the difference of two states; at 12 kHz the states are up to 4 times less) */
	if (2.0f * b->gm * b->peak * (b->half ? 4.0f : 1.0f) >= 0.25f) {
		return false;
	}
	fx_bank_rest(b);
	return true;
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
