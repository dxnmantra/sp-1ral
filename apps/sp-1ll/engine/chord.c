/*
 * sp-1ll chords (chord.h). Envelopes run as linear segments between events (a release
 * segment ends on its exponential curve), so every target computes the same samples; states
 * are flushed below 1e-12 at each block end, as in fx.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#if defined(__ARM_FEATURE_SAT)
#include <arm_acle.h>
#endif
#include "chord.h"
#include "fx.h"

#define BLK      96      /* ENG_BLOCK */
#define RATE     48000.0f
#define TINY     1e-12f
#define E_OFF    1e-4f   /* -80 dB: a releasing tone is off */
#define SH_W     1440.0f /* shifter window: 30 ms */
#define SH_HALF  720
#define SH_D0    2.0f    /* shortest delay: a linear read stays behind the write */
#define SLEW     0.4f    /* a stem shift change: 96 / 240 per block = 5 ms */
#define TUNE_ATT 120.0f  /* frames back up after a dip (2.5 ms) */
#define LMASK    (CH_LINE - 1)
#define SMASK    (CH_STR - 1)

enum { S_OFF, S_ATT, S_SUS, S_REL, S_DIP };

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

static inline int16_t sat16(float x)
{
	int32_t v = (int32_t)x;

#if defined(__ARM_FEATURE_SAT)
	return (int16_t)__ssat(v, 16);
#else
	return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
#endif
}

/* ---- theory ---- */

static const int8_t scale[2][7] = {{0, 2, 4, 5, 7, 9, 11}, {0, 2, 3, 5, 7, 8, 10}};

static int sc(const int8_t *s, int i)
{
	return s[i % 7] + 12 * (i / 7);
}

void ch_tones(const struct ch_q *q, int8_t iv[4], int8_t hv[3], int8_t *root)
{
	const int8_t *s = scale[q->key >> 7 & 1u];
	int i = q->deg >= 1 && q->deg <= 7 ? q->deg - 1 : 0;
	int r = s[i], th = sc(s, i + 2) - r, fi = sc(s, i + 4) - r, se = sc(s, i + 6) - r;
	int ni = sc(s, i + 8) - r;
	bool pw = false, six = false, add = false;
	int v[4], h[3];

	if (q->vdn) {
		if (q->pdn == 1) { /* dim (dim7 in the 7th zone) */
			th = 3;
			fi = 6;
			se = 9;
		} else if (q->pdn == 2) {
			pw = true;
		} else { /* flip major / minor, perfect 5th */
			th = th == 4 ? 3 : 4;
			fi = 7;
		}
	}
	if (q->vup) {
		th = q->pup == 0 ? 5 : q->pup == 1 ? 2 : th;
		add = q->pup == 2;
		six = q->pup == 3;
		pw |= q->pup == 4;
	}
	se = six ? 9 : se;
	if (pw) {
		v[0] = 0, v[1] = 7, v[2] = 12, v[3] = 19;
		h[0] = 0, h[1] = 7, h[2] = 12;
	} else if (q->zone == 0) {
		v[0] = 0, v[1] = th, v[2] = fi, v[3] = add ? 14 : six ? 9 : 12;
		h[0] = 0, h[1] = th, h[2] = fi;
	} else if (q->zone == 1 && !add) {
		v[0] = 0, v[1] = th, v[2] = fi, v[3] = se;
		h[0] = 0, h[1] = th, h[2] = se;
	} else { /* 9th (and add9 over a 7th): the 5th goes */
		v[0] = 0, v[1] = th, v[2] = se, v[3] = ni;
		h[0] = th, h[1] = se, h[2] = ni;
	}
	for (int k = 0; k < 4; k++) {
		iv[k] = (int8_t)(r + v[k]);
	}
	for (int k = 0; k < 3; k++) {
		hv[k] = (int8_t)(r + h[k]);
	}
	*root = (int8_t)r;
}

void ch_voice(const int8_t iv[4], int tonic, int center, const uint8_t *prev, uint8_t out[4])
{
	int pc[4], nd = 0, bc = 0x7FFFFFFF, bm = 0x7FFFFFFF;

	for (int k = 0; k < 4; k++) { /* distinct pitch classes, in chord order */
		int p = (tonic + iv[k]) % 12;
		bool dup = false;

		for (int m = 0; m < nd; m++) {
			dup |= pc[m] == p;
		}
		if (!dup) {
			pc[nd++] = p;
		}
	}
	for (int j = 0; j < nd; j++) {
		int v[4], sum = 0;

		v[0] = pc[j];
		for (int m = 1; m < 4; m++) {
			if (m < nd) {
				v[m] = pc[(j + m) % nd];
				while (v[m] <= v[m - 1]) {
					v[m] += 12;
				}
			} else {
				v[m] = v[m - nd] + 12; /* double from the bottom, an octave up */
			}
		}
		for (int m = 0; m < 4; m++) {
			sum += v[m];
		}
		int d = 4 * center - sum, o0 = (d >= 0 ? d + 24 : d - 23) / 48;

		for (int o = o0 - 1; o <= o0 + 1; o++) {
			int s = sum + 48 * o, dm = s - 4 * center, cost = 0;

			dm = dm < 0 ? -dm : dm;
			if (dm > 4 * 7 || v[0] + 12 * o < 0 || v[3] + 12 * o > 127) {
				continue;
			}
			for (int m = 0; prev && m < 4; m++) {
				int x = v[m] + 12 * o - prev[m];

				cost += x < 0 ? -x : x;
			}
			cost = prev ? cost : dm;
			if (cost < bc || (cost == bc && dm < bm)) {
				bc = cost;
				bm = dm;
				for (int m = 0; m < 4; m++) {
					out[m] = (uint8_t)(v[m] + 12 * o);
				}
			}
		}
	}
}

int ch_arp_idx(int pat, int dir, uint32_t k, int n, uint32_t *rng)
{
	uint32_t i;
	bool down;

	if (n < 1) {
		return 0;
	}
	if (pat == CH_RANDOM) {
		return (int)(fx_rng(rng) % (uint32_t)n);
	}
	if (pat == CH_UPDOWN && n > 1) {
		uint32_t p = 2u * (uint32_t)n - 2u, s = k % p;

		i = s < (uint32_t)n ? s : p - s;
		down = dir < 0;
	} else {
		i = k % (uint32_t)n;
		down = (pat == CH_DOWN) != (dir < 0);
	}
	return down ? n - 1 - (int)i : (int)i;
}

float ch_shift(int tone, int root, float nrel, bool par)
{
	if (par) {
		int r = root % 12;

		r = r > 6 ? r - 12 : r < -5 ? r + 12 : r;
		r += tone - root;
		return (float)(r ? r : -12); /* a copy on the stem's own note: an octave down */
	}
	float s = (float)tone - nrel;

	while (s >= 5.5f) {
		s -= 12.0f;
	}
	while (s < -6.5f) {
		s += 12.0f;
	}
	return s > -0.5f && s < 0.5f ? s - 12.0f : s;
}

/* ---- sound ---- */

void ch_init(struct chord *c, uint32_t seed)
{
	memset(c, 0, sizeof(*c));
	c->rng = seed ? seed : 1u;
}

static float knob(const uint8_t *p, int i, uint8_t def)
{
	return (float)(p[i] ? p[i] : def);
}

void ch_load(struct chord *c, union ch_buf *b, int type, const uint8_t *p)
{
	uint32_t rng = c->rng;
	bool stem = type == CH_HARM || type == CH_ARP;

	memset(c, 0, sizeof(*c));
	c->rng = rng;
	c->type = (uint8_t)type;
	/* params (0 = the default): tone, attack (x 4 ms), release (x 8 ms), detune (pad: / 8
	 * cents) or decay (pluck: x 16 ms), level
	 */
	c->level = knob(p, 4, 180) * (1.0f / 255.0f);
	c->att = knob(p, 1, type == CH_PAD ? 8 : 1) * 4.0f * 48.0f;
	c->rel = knob(p, 2, type == CH_PAD ? 50 : type == CH_PLUCK ? 40 : 20) * 8.0f * 48.0f;
	c->cut = 150.0f * fx_exp2(knob(p, 0, 128) * (7.0f / 255.0f));
	c->det = type == CH_PLUCK ? knob(p, 3, 125) * 16.0f * 48.0f : knob(p, 3, 64) * 0.125f;
	if (stem) {
		memset(b->st.line, 0, sizeof(b->st.line));
	} else if (type == CH_PLUCK) {
		memset(b->str, 0, sizeof(b->str));
	}
}

bool ch_post(struct chord *c, uint64_t at, int kind, int tone, float v, int oct)
{
	int i = c->nev;

	if (c->nev == CH_EVQ) {
		return false;
	}
	while (i > 0 && c->ev[i - 1].at > at) {
		c->ev[i] = c->ev[i - 1];
		i--;
	}
	c->ev[i] = (struct ch_ev){.at = at, .kind = (uint8_t)kind, .tone = (uint8_t)tone,
				  .oct = (int8_t)oct, .v = v};
	c->nev++;
	return true;
}

void ch_cancel(struct chord *c, int kind, uint64_t at)
{
	int n = 0;

	for (int i = 0; i < c->nev; i++) {
		if (c->ev[i].at < at || (kind && c->ev[i].kind != kind)) {
			c->ev[n++] = c->ev[i];
		}
	}
	c->nev = (uint8_t)n;
}

bool ch_silent(const struct chord *c)
{
	for (int k = 0; k < CH_TONES; k++) {
		if (c->t[k].stage != S_OFF) {
			return false;
		}
	}
	return c->nev == 0;
}

static bool stem(const struct chord *c)
{
	return c->type == CH_HARM || c->type == CH_ARP;
}

/* A stem tone's target shift; harmonizer copies that land on an earlier copy's shift go an
 * octave down.
 */
static float stem_tgt(const struct chord *c, int k)
{
	const struct ch_tone *t = &c->t[k];
	float s = ch_shift((int)t->note, c->root, c->nrel, c->par) + 12.0f * (float)t->oct;

	for (int j = 0; c->type == CH_HARM && j < k; j++) {
		if (c->t[j].stage != S_OFF && absf(c->t[j].tgt - s) < 0.5f) {
			s -= 12.0f;
		}
	}
	return s;
}

/* Per tone, from its note / shift, the base and the bend: increments, delay, phase step. */
static void tone_ctl(struct chord *c, int k)
{
	struct ch_tone *t = &c->t[k];

	if (c->type == CH_PAD) {
		float f = 440.0f * fx_exp2((t->note - 69.0f + c->bend) * (1.0f / 12.0f) + c->base * (1.0f / 1200.0f));
		float dd = fx_exp2(c->det * (1.0f / 1200.0f));

		t->d = f * dd * (1.0f / RATE);
		t->g = f / dd * (1.0f / RATE);
		t->d = t->d > 0.45f ? 0.45f : t->d;
		t->g = t->g > 0.45f ? 0.45f : t->g;
	} else if (c->type == CH_PLUCK) {
		float f = 440.0f * fx_exp2((t->note - 69.0f + c->bend) * (1.0f / 12.0f) + c->base * (1.0f / 1200.0f));
		float per = RATE / f, d = per - 0.5f;

		/* a downward bend clamps where the delay would pass the string's buffer */
		t->d = d < 2.0f ? 2.0f : d > (float)(CH_STR - 4) ? (float)(CH_STR - 4) : d;
		/* loop gain: -60 dB over the decay (sustain) or the release, x 0.5 for the averager */
		float tt = t->stage == S_REL ? c->rel : c->det;

		t->g = 0.5f * fx_exp2(-9.965784f * (t->d + 0.5f) / tt);
	} else if (stem(c)) {
		float s = t->st + c->bend;

		s = s > 24.0f ? 24.0f : s < -24.0f ? -24.0f : s;
		float d = (1.0f - fx_exp2(s * (1.0f / 12.0f))) * (1.0f / SH_W);

		t->dph = (int32_t)(d * 4294967296.0f);
		d = (float)t->dph * (1.0f / 4294967296.0f); /* the rotation turns as the phase does */
		t->rot[0] = fx_sin1(d + 0.25f);
		t->rot[1] = fx_sin1(d);
	}
}

static void ev_apply(struct chord *c, const struct ch_ev *ev)
{
	struct ch_tone *t = &c->t[ev->tone & 3u];

	if (ev->kind == CH_EV_ON) {
		bool was = t->stage != S_OFF;

		t->note = ev->v;
		t->oct = ev->oct;
		t->stage = S_ATT;
		t->rel = 1.0f / c->att;
		if (c->type == CH_PLUCK) {
			t->e = 1.0f; /* the excitation is the attack */
			t->stage = S_SUS;
			t->exc = 0;
			tone_ctl(c, ev->tone & 3u);
			t->exc = (uint32_t)(t->d + 1.5f); /* one period of noise */
			t->nz = c->rng = c->rng * 1664525u + 1013904223u;
		} else if (stem(c)) {
			t->tgt = stem_tgt(c, ev->tone & 3u);
			t->st = was ? t->st : t->tgt;
			t->slew = was ? absf(t->tgt - t->st) * SLEW : 0.0f;
		}
	} else if (ev->kind == CH_EV_OFF) {
		if (t->stage != S_OFF) {
			t->stage = S_REL;
			t->rel = -9.965784f / c->rel; /* log2 per frame: -60 dB over the release */
		}
	} else if (ev->kind == CH_EV_DIP) {
		/* a releasing tone goes on releasing: a dip would take it back up at the retune,
		 * with nothing left to let it go (a re-voice after the keys came up: it rang on)
		 */
		if (t->stage != S_OFF && t->stage != S_REL) {
			t->stage = S_DIP;
			t->dip = (uint32_t)ev->v;
		}
	} else if (ev->kind == CH_EV_TUNE) {
		t->note = ev->v;
		t->oct = ev->oct;
		if (stem(c)) {
			t->tgt = t->st = stem_tgt(c, ev->tone & 3u);
			t->slew = 0.0f;
		}
		if (t->stage == S_DIP) {
			t->stage = S_ATT;
			t->rel = 1.0f / TUNE_ATT;
		}
	}
	tone_ctl(c, ev->tone & 3u);
}

/* The envelope over n frames from e: its value at the segment end (and the stage after). */
static float env_end(struct ch_tone *t, int n, uint8_t *stage)
{
	float e = t->e;

	*stage = t->stage;
	switch (t->stage) {
	case S_ATT:
		e += (float)n * t->rel;
		if (e >= 1.0f) {
			e = 1.0f;
			*stage = S_SUS;
		}
		return e;
	case S_SUS:
		return 1.0f;
	case S_REL:
		e *= fx_exp2(t->rel * (float)n);
		if (e < E_OFF) {
			e = 0.0f;
			*stage = S_OFF;
		}
		return e;
	case S_DIP:
		if ((uint32_t)n >= t->dip) {
			t->dip = 0;
			return 0.0f;
		}
		e -= e * (float)n / (float)t->dip;
		t->dip -= (uint32_t)n;
		return e;
	default:
		return 0.0f;
	}
}

static inline float saw(float p, float dt, float idt)
{
	float y = p + p - 1.0f;

	if (p < dt) {
		float t = p * idt;

		y -= t + t - t * t - 1.0f;
	} else if (p > 1.0f - dt) {
		float t = (p - 1.0f) * idt;

		y -= t * t + t + t + 1.0f;
	}
	return y;
}

/* The pad over [s0, s1): n tones at once, 2 PolyBLEP saws each, into the filter's input. */
static inline __attribute__((always_inline)) void pad_n(struct ch_tone **t, const float *e0,
							const float *de, int n, float *pre, int s0,
							int s1)
{
	float p0[4], p1[4], d0[4], d1[4], i0[4], i1[4], e[4];

	for (int k = 0; k < n; k++) {
		p0[k] = t[k]->p[0];
		p1[k] = t[k]->p[1];
		d0[k] = t[k]->d;
		d1[k] = t[k]->g;
		i0[k] = 1.0f / d0[k];
		i1[k] = 1.0f / d1[k];
		e[k] = e0[k];
	}
	for (int i = s0; i < s1; i++) {
		float acc = 0.0f;

		for (int k = 0; k < n; k++) {
			p0[k] += d0[k];
			p0[k] = p0[k] >= 1.0f ? p0[k] - 1.0f : p0[k];
			p1[k] += d1[k];
			p1[k] = p1[k] >= 1.0f ? p1[k] - 1.0f : p1[k];
			acc += e[k] * (saw(p0[k], d0[k], i0[k]) + saw(p1[k], d1[k], i1[k]));
			e[k] += de[k];
		}
		pre[i] = acc;
	}
	for (int k = 0; k < n; k++) {
		t[k]->p[0] = p0[k];
		t[k]->p[1] = p1[k];
	}
}

static void pad_seg(struct ch_tone **t, const float *e0, const float *de, int n, float *pre, int s0,
		    int s1)
{
	if (n == 1) {
		pad_n(t, e0, de, 1, pre, s0, s1);
	} else if (n == 2) {
		pad_n(t, e0, de, 2, pre, s0, s1);
	} else if (n == 3) {
		pad_n(t, e0, de, 3, pre, s0, s1);
	} else if (n == 4) {
		pad_n(t, e0, de, 4, pre, s0, s1);
	}
}

/* One string over [s0, s1): a delay of d = di + fr frames (a fixed read offset and fraction
 * per segment), the two-point averager, the loop gain (decay, or the release's damping); its
 * first period is excited with noise, the brightness from tone. No envelope: the string is it.
 */
static void pluck_seg(struct chord *c, int16_t *bs, struct ch_tone *t, float *y, int s0, int s1)
{
	int di = (int)t->d;
	uint32_t off = (uint32_t)(CH_STR - di - 1);
	float f = 1.0f - (t->d - (float)di), g = t->g, x1 = t->x1;
	uint32_t w = t->w;
	int i = s0;

	if (t->exc) { /* the excitation: a period of noise, brightness from tone */
		uint32_t nz = t->nz;
		float k = c->cut * (1.0f / 20000.0f), lp = 0.0f, amp = 14000.0f / 2147483648.0f;

		k = k > 1.0f ? 1.0f : k;
		for (; i < s1 && t->exc; i++, t->exc--) {
			uint32_t r0 = (w + off) & SMASK;
			float x0 = bs[r0], xa = x0 + f * ((float)bs[(r0 + 1) & SMASK] - x0);
			float v = g * (xa + x1);

			nz = nz * 1664525u + 1013904223u;
			lp += k * ((float)(int32_t)nz * amp - lp);
			v += lp;
			x1 = xa;
			bs[w] = sat16(v);
			w = (w + 1) & SMASK;
			y[i] += v;
		}
		t->nz = nz;
	}
	for (; i < s1; i++) {
		uint32_t r0 = (w + off) & SMASK;
		float x0 = bs[r0], xa = x0 + f * ((float)bs[(r0 + 1) & SMASK] - x0);
		float v = g * (xa + x1);

		x1 = xa;
		bs[w] = sat16(v);
		w = (w + 1) & SMASK;
		y[i] += v;
	}
	t->x1 = x1;
	t->w = w;
}

/* The stem shifter over [s0, s1): per tone one tap pair W / 2 apart on the mono line, Hann
 * crossfaded (cos from a rotation started from the phase), linear reads; n tones at once (the
 * output and the read position shared); w0 = the line index of frame 0.
 */
static inline __attribute__((always_inline)) void shift_n(const float *ln, struct ch_tone **t,
							  const float *e0, const float *de, int n,
							  uint32_t w0, float *y, int s0, int s1)
{
	float cc[3], sn[3], ca[3], sa[3], e[3];
	uint32_t ph[3];
	int32_t dp[3];
	float qb = (float)(w0 + (uint32_t)s0 + 2u * CH_LINE) - SH_D0;

	for (int k = 0; k < n; k++) {
		float p = (float)(t[k]->ph >> 8) * (1.0f / 16777216.0f);

		ph[k] = t[k]->ph;
		dp[k] = t[k]->dph;
		cc[k] = fx_sin1(p + 0.25f);
		sn[k] = fx_sin1(p);
		ca[k] = t[k]->rot[0];
		sa[k] = t[k]->rot[1];
		e[k] = e0[k];
	}
	for (int i = s0; i < s1; i++) {
		float acc = 0.0f;

		for (int k = 0; k < n; k++) {
			float c0 = cc[k];

			ph[k] += (uint32_t)dp[k];
			cc[k] = c0 * ca[k] - sn[k] * sa[k];
			sn[k] = sn[k] * ca[k] + c0 * sa[k];
			float q = qb - (float)(ph[k] >> 8) * (SH_W / 16777216.0f);
			int ia = (int)q, ib = ia - SH_HALF + (int)(ph[k] >> 31) * (2 * SH_HALF);
			float f = q - (float)ia;
			const float *pa = &ln[ia & LMASK], *pb = &ln[ib & LMASK];
			float xa = pa[0] + f * (pa[1] - pa[0]);
			float xb = pb[0] + f * (pb[1] - pb[0]);

			acc += e[k] * (xb + (0.5f - 0.5f * cc[k]) * (xa - xb));
			e[k] += de[k];
		}
		qb += 1.0f;
		y[i] += acc;
	}
	for (int k = 0; k < n; k++) {
		t[k]->ph = ph[k];
	}
}

static void shift_seg(const float *ln, struct ch_tone **t, const float *e0, const float *de, int n,
		      uint32_t w0, float *y, int s0, int s1)
{
	if (n == 1) {
		shift_n(ln, t, e0, de, 1, w0, y, s0, s1);
	} else if (n == 2) {
		shift_n(ln, t, e0, de, 2, w0, y, s0, s1);
	} else if (n == 3) {
		shift_n(ln, t, e0, de, 3, w0, y, s0, s1);
	}
}

static void seg(struct chord *c, union ch_buf *b, float *y, uint32_t w0, int s0, int s1)
{
	int n = s1 - s0, ns = 0;
	bool pad = c->type == CH_PAD;
	struct ch_tone *st[CH_TONES];
	float se[CH_TONES], sd[CH_TONES];

	if (n <= 0) {
		return;
	}
	for (int k = 0; k < CH_TONES; k++) {
		struct ch_tone *t = &c->t[k];
		uint8_t s;

		if (t->stage == S_OFF) {
			continue;
		}
		float e1 = env_end(t, n, &s), de = (e1 - t->e) / (float)n;

		if (c->type == CH_PLUCK) {
			pluck_seg(c, b->str[k], t, y, s0, s1);
		} else if (pad || ns < 3) {
			st[ns] = t;
			se[ns] = t->e;
			sd[ns++] = de;
		}
		t->e = e1;
		t->stage = s;
	}
	if (pad) {
		pad_seg(st, se, sd, ns, y, s0, s1); /* the filter's input, filtered in place below */
	} else if (ns) {
		shift_seg(b->st.line, st, se, sd, ns, w0, y, s0, s1);
	}
	if (pad || c->damp) { /* the shared low-pass over the tones' sum; the chord filter */
		float cut = pad && c->cut < 18000.0f ? c->cut : 18000.0f, k = 1.41421356f;
		float gain = pad ? 1600.0f : 1.0f;

		if (c->damp) {
			float f = CH_F_LO * fx_exp2((float)c->fc * (CH_F_OCT / 65535.0f));

			cut = f < cut ? f : cut;
			k = c->damp < 181 ? (float)c->damp * (1.0f / 128.0f) : k;
		}
		float g = fx_tan(3.14159265f * cut * (1.0f / RATE));
		float a1 = 1.0f / (1.0f + g * (g + k)), a2 = g * a1, a3 = g * a2;
		float ic1 = c->ic1, ic2 = c->ic2;

		for (int i = s0; i < s1; i++) {
			float v3 = y[i] - ic2, v1 = a1 * ic1 + a2 * v3, v2 = ic2 + a2 * ic1 + a3 * v3;

			ic1 = 2.0f * v1 - ic1;
			ic2 = 2.0f * v2 - ic2;
			y[i] = gain * v2;
		}
		c->ic1 = ic1;
		c->ic2 = ic2;
	}
}

void ch_render(struct chord *c, union ch_buf *b, const float *src, float *y, uint64_t t0)
{
	uint32_t w0 = c->w;
	int s0 = 0;

	if (stem(c)) { /* the block is written first: every read lags its frame's write */
		uint32_t w = w0, n1 = CH_LINE - w < BLK ? CH_LINE - w : BLK;

		memcpy(&b->st.line[w], src, sizeof(float) * n1);
		memcpy(&b->st.line[0], src + n1, sizeof(float) * (BLK - n1));
		b->st.line[CH_LINE] = b->st.line[0];
		c->w = (w + BLK) & LMASK;
		for (int k = 0; k < CH_TONES; k++) { /* shifts follow the source's note, slewed */
			struct ch_tone *t = &c->t[k];

			if (t->stage == S_OFF) {
				continue;
			}
			float tg = stem_tgt(c, k), d;

			if (absf(tg - t->tgt) > 1e-4f) {
				t->slew = absf(tg - t->st) * SLEW;
				t->tgt = tg;
			}
			d = t->tgt - t->st;
			t->st = absf(d) <= t->slew ? t->tgt : t->st + (d > 0.0f ? t->slew : -t->slew);
		}
	}
	memset(y, 0, sizeof(float) * BLK); /* (src is read: y may be the same buffer) */
	for (int k = 0; k < CH_TONES; k++) {
		if (c->t[k].stage != S_OFF) {
			tone_ctl(c, k);
		}
	}
	for (;;) {
		int s1 = BLK;

		if (c->nev && c->ev[0].at < t0 + BLK) {
			int64_t o = (int64_t)(c->ev[0].at - t0);

			s1 = c->ev[0].at < t0 || o < s0 ? s0 : (int)o;
		}
		seg(c, b, y, w0, s0, s1);
		s0 = s1;
		if (s1 == BLK) {
			break;
		}
		struct ch_ev ev = c->ev[0];

		memmove(&c->ev[0], &c->ev[1], sizeof(ev) * (size_t)(c->nev - 1));
		c->nev--;
		ev_apply(c, &ev);
	}
	flush(&c->ic1);
	flush(&c->ic2);
	for (int k = 0; k < CH_TONES; k++) {
		flush(&c->t[k].x1);
		flush(&c->t[k].e);
	}
}
