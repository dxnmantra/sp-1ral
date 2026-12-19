/*
 * sp-1ll live input (live.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "live.h"

#define BLK_FRAMES 96 /* the engine's block (ENG_BLOCK) */
/* The PI loop, per block on the fill error in frames (a ratio offset e moves the fill by
 * -96 e frames a block): natural frequency 1 / 2000 blocks (~4 s), damping 1; the fill is
 * smoothed over 64 blocks first (the claim's timing noise).
 */
#define KP   1.04e-5f
#define KI   2.6e-9f
#define EMAX (LIVE_PPM * 1e-6f)
#define IMAX (EMAX / KI)
#define FL_A (1.0f / 64.0f)

static float clampf(float x, float lo, float hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

void live_put(struct live_in *in, const int16_t *pcm, unsigned n, uint32_t now)
{
	atomic_fetch_add(&in->busy, 1u);
	int16_t *jb = atomic_load(&in->jb);
	unsigned w = atomic_load_explicit(&in->wr, memory_order_relaxed);
	unsigned r = atomic_load_explicit(&in->rd, memory_order_acquire);

	if (jb == NULL) {
		atomic_fetch_add(&in->idle, n);
	} else if (n > LIVE_JB - (w - r)) {
		atomic_fetch_add(&in->over, n);
	} else {
		for (unsigned i = 0; i < n; i++) {
			unsigned k = (w + i) & (LIVE_JB - 1u);

			jb[2 * k] = pcm[2 * i];
			jb[2 * k + 1] = pcm[2 * i + 1];
		}
		/* wr before t: the reader takes t, wr, t again (the USB thread is never preempted by
		 * the audio thread, so a reader that saw both t equal saw the pair this wrote)
		 */
		atomic_store_explicit(&in->wr, w + n, memory_order_release);
		atomic_store_explicit(&in->t, now, memory_order_release);
	}
	atomic_fetch_sub(&in->busy, 1u);
}

void live_start(struct live *l, uint8_t (*cache)[ADPCM_BLOCK], int ncache, int16_t *dec, float hz)
{
	struct live_in *in = &l->in;
	float g = (float)atomic_load(&in->gain) * (1.0f / 65536.0f);

	memset((uint8_t *)l + sizeof(l->in), 0, sizeof(*l) - sizeof(l->in));
	l->ring = cache;
	l->nring = ncache - LIVE_JB_BLKS;
	l->dec = dec;
	l->dec_f0 = -1;
	l->inc = (uint64_t)1 << 32;
	l->st = LIVE_WAIT;
	l->hz = hz;
	l->fl = LIVE_TARGET;
	l->g0 = l->g1 = g;
	atomic_store(&in->rd, atomic_load(&in->wr)); /* empty: the USB side writes nothing yet */
	atomic_store_explicit(&in->jb, (int16_t *)cache[l->nring], memory_order_release);
}

void live_stop(struct live *l)
{
	atomic_store(&l->in.jb, NULL);
	l->st = LIVE_OFF;
}

bool live_idle(const struct live *l)
{
	return atomic_load(&l->in.jb) == NULL && atomic_load(&l->in.busy) == 0;
}

static void to_wait(struct live *l)
{
	l->st = LIVE_WAIT;
	l->ufd = -1.0f / BLK_FRAMES;
	l->E0 = l->E;
}

void live_fade(struct live *l)
{
	if (l->st == LIVE_RUN) {
		to_wait(l);
	}
	l->E0 = INT64_MAX / 2; /* no fade in until live_resume */
}

void live_resume(struct live *l)
{
	l->E0 = l->E;
}

bool live_silent(const struct live *l)
{
	return l->uf <= 0.0f;
}

/* Stream frame f into x: from the decoded block, else the ring (up to the write point). */
static bool fetch(struct live *l, int64_t f, float *x)
{
	if (f >= l->E || f < 0) {
		return false;
	}
	int64_t k = f - l->dec_f0;

	if (l->dec_f0 < 0 || k < 0 || k >= ADPCM_FRAMES) {
		int64_t f0, cur0 = l->E - l->enc.k; /* the block being written starts here */
		int slot, back;

		if (l->dec_f0 >= 0 && k >= ADPCM_FRAMES && k < 2 * ADPCM_FRAMES) {
			f0 = l->dec_f0 + ADPCM_FRAMES; /* the next block: the common case */
			slot = l->dec_slot + 1 == l->nring ? 0 : l->dec_slot + 1;
			back = f0 < cur0 ? (int)((cur0 - f0) / ADPCM_FRAMES) : 0;
		} else {
			back = f < cur0 ? (int)((cur0 - f + ADPCM_FRAMES - 1) / ADPCM_FRAMES) : 0;
			f0 = cur0 - (int64_t)back * ADPCM_FRAMES;
			slot = (l->eslot - back % l->nring + l->nring) % l->nring;
		}
		if (back >= l->nring) {
			return false; /* written over */
		}
		if (adpcm_dec_start(&l->ds, l->ring[slot], l->dec) != 0) {
			return false;
		}
		l->dec_f0 = f0;
		l->dec_slot = slot;
		k = f - f0;
	}
	if (k >= l->ds.k) {
		int64_t avail = l->E - l->dec_f0;

		adpcm_dec_run(&l->ds, l->ring[l->dec_slot], l->dec,
			      avail < ADPCM_FRAMES ? (int)avail : ADPCM_FRAMES);
		if (k >= l->ds.k) {
			return false;
		}
	}
	x[0] = (float)l->dec[2 * k];
	x[1] = (float)l->dec[2 * k + 1];
	return true;
}

void live_claim(struct live *l, uint32_t now)
{
	struct live_in *in = &l->in;
	unsigned w, t, t2;

	if (l->st == LIVE_OFF) {
		return;
	}
	do {
		t = atomic_load_explicit(&in->t, memory_order_acquire);
		w = atomic_load_explicit(&in->wr, memory_order_acquire);
		t2 = atomic_load_explicit(&in->t, memory_order_acquire);
	} while (t != t2);
	unsigned r = atomic_load_explicit(&in->rd, memory_order_relaxed), n = w - r;
	const int16_t *jb = (const int16_t *)l->ring[l->nring];

	l->quiet = n ? 0 : l->quiet < 255 ? l->quiet + 1 : 255;
	while (n) { /* everything that came in: into the ring */
		unsigned k = r & (LIVE_JB - 1u), run = LIVE_JB - k < n ? LIVE_JB - k : n;
		int took = adpcm_enc_run(&l->enc, l->ring[l->eslot], jb + 2 * k, (int)run);

		r += (unsigned)took;
		n -= (unsigned)took;
		l->E += took;
		if (l->enc.k == 0) {
			l->eslot = l->eslot + 1 == l->nring ? 0 : l->eslot + 1;
		}
	}
	atomic_store_explicit(&in->rd, r, memory_order_release);

	/* the fill at the claim: the last packet's frames run on since its stamp */
	int32_t dt = (int32_t)(now - t);
	float x = dt > 0 ? (float)dt * (48000.0f / l->hz) : 0.0f;
	float fill = (float)(l->E - l->P) + (x < 48.0f ? x : 48.0f);

	l->g0 = l->g1;
	l->g1 = (float)atomic_load(&in->gain) * (1.0f / 65536.0f);
	if (l->st == LIVE_RUN) {
		if (l->quiet >= LIVE_QUIET) {
			l->stops++;
			to_wait(l);
		} else if (fill > LIVE_MAXLAG || fill < 8.0f) {
			l->resyncs++;
			to_wait(l);
		} else {
			l->fl += (fill - l->fl) * FL_A;
			float err = l->fl - LIVE_TARGET;

			l->I = clampf(l->I + err, -IMAX, IMAX);
			l->e = clampf(KP * err + KI * l->I, -EMAX, EMAX);
			l->inc = (uint64_t)((int64_t)1 << 32) + (uint64_t)(int64_t)(l->e * 4294967296.0f);
		}
	} else if (l->uf <= 0.0f && l->quiet == 0 && l->E - l->E0 >= LIVE_TARGET) {
		/* refilled: LIVE_TARGET behind the input, a 2 ms fade in */
		float h[4][2];
		int64_t p = l->E - LIVE_TARGET;
		bool ok = true;

		for (int i = 0; i < 4 && ok; i++) {
			ok = fetch(l, p + i - 1 < 0 ? 0 : p + i - 1, h[i]);
		}
		if (ok) {
			memcpy(l->h, h, sizeof(h));
			l->P = p;
			l->frac = 0;
			l->fl = LIVE_TARGET;
			l->ufd = 1.0f / BLK_FRAMES;
			l->st = LIVE_RUN;
		}
	}
}

/* 4-point, 3rd-order Hermite (engine.c's). */
static inline float hermite(float x0, float x1, float x2, float x3, float t)
{
	float c = 0.5f * (x2 - x0), v = x1 - x2, w = c + v;
	float a = w + v + 0.5f * (x3 - x1), b = w + a;

	return ((a * t - b) * t + c) * t + x1;
}

void live_render(struct live *l, const float *g, float *L, float *R, int n)
{
	if (l->st == LIVE_OFF) {
		return;
	}
	float gs = (l->g1 - l->g0) * (1.0f / BLK_FRAMES);

	for (int i = 0; i < n; i++) {
		float gv = l->g0 + gs * (float)(i + 1), a = g[i] * l->uf * gv;

		if (a != 0.0f) {
			float t = (float)l->frac * (1.0f / 4294967296.0f);

			L[i] += a * hermite(l->h[0][0], l->h[1][0], l->h[2][0], l->h[3][0], t);
			R[i] += a * hermite(l->h[0][1], l->h[1][1], l->h[2][1], l->h[3][1], t);
		}
		l->uf = clampf(l->uf + l->ufd, 0.0f, 1.0f);
		if (l->st != LIVE_RUN) {
			continue;
		}
		uint64_t acc = (uint64_t)l->frac + l->inc;
		uint32_t steps = (uint32_t)(acc >> 32);

		l->frac = (uint32_t)acc;
		while (steps--) {
			float x[2];

			if (!fetch(l, l->P + 3, x)) {
				l->under++;
				to_wait(l); /* the history holds while it fades */
				break;
			}
			l->P++;
			l->h[0][0] = l->h[1][0];
			l->h[0][1] = l->h[1][1];
			l->h[1][0] = l->h[2][0];
			l->h[1][1] = l->h[2][1];
			l->h[2][0] = l->h[3][0];
			l->h[2][1] = l->h[3][1];
			l->h[3][0] = x[0];
			l->h[3][1] = x[1];
		}
	}
	l->g0 += gs * (float)n; /* a segment: the rest of the block ramps on from here */
}
