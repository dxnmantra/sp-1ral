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

void live_start(struct live *l, int16_t *jb, float hz)
{
	struct live_in *in = &l->in;
	float g = (float)atomic_load(&in->gain) * (1.0f / 65536.0f);

	memset((uint8_t *)l + sizeof(l->in), 0, sizeof(*l) - sizeof(l->in));
	l->jb = jb;
	l->E = atomic_load(&in->wr); /* empty: the USB side writes nothing yet */
	l->inc = (uint64_t)1 << 32;
	l->st = LIVE_WAIT;
	l->hz = hz;
	l->fl = LIVE_TARGET;
	l->g0 = l->g1 = g;
	l->ov = atomic_load(&in->over);
	atomic_store(&in->rd, (unsigned)l->E);
	atomic_store_explicit(&in->jb, jb, memory_order_release);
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

/* Stream frame f into x: written, and not yet handed back to the USB side (rd <= f). */
static bool fetch(const struct live *l, int64_t f, float *x)
{
	if (f >= l->E || f < l->E - (int64_t)LIVE_JB || f < 0) {
		return false;
	}
	const int16_t *s = l->jb + 2 * ((uint32_t)f & (LIVE_JB - 1u));

	x[0] = (float)s[0];
	x[1] = (float)s[1];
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
	unsigned n = w - (unsigned)l->E, ov = atomic_load(&in->over);

	l->quiet = n ? 0 : l->quiet < 255 ? l->quiet + 1 : 255;
	l->E += n;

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
		} else if (fill > LIVE_MAXLAG || fill < 8.0f || ov != l->ov) {
			/* out of range, or frames dropped (the buffer was full: the audio side fell
			 * behind, the reader's frames are old)
			 */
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
		int64_t p = l->E - LIVE_TARGET;

		if (fetch(l, p, l->h[0]) && fetch(l, p + 1, l->h[1])) {
			l->P = p;
			l->frac = 0;
			l->fl = LIVE_TARGET;
			l->ufd = 1.0f / BLK_FRAMES;
			l->st = LIVE_RUN;
		}
	}
	l->ov = ov;
	/* the frames before the reader go back to the USB side (waiting: all but the target's) */
	int64_t keep = l->st == LIVE_RUN || l->uf > 0.0f ? l->P : l->E - LIVE_TARGET - 1;

	if (keep > l->E - (int64_t)LIVE_JB && (int32_t)((unsigned)keep - atomic_load(&in->rd)) > 0) {
		atomic_store_explicit(&in->rd, (unsigned)keep, memory_order_release);
	}
}

void live_render(struct live *l, const float *g, float *L, float *R, int n)
{
	if (l->st == LIVE_OFF) {
		return;
	}
	float gs = (l->g1 - l->g0) * (1.0f / BLK_FRAMES);
	float h0l = l->h[0][0], h0r = l->h[0][1], h1l = l->h[1][0], h1r = l->h[1][1];

	for (int i = 0; i < n; i++) {
		float gv = l->g0 + gs * (float)(i + 1), a = g[i] * l->uf * gv;

		if (a != 0.0f) {
			float t = (float)l->frac * (1.0f / 4294967296.0f);

			L[i] += a * (h0l + (h1l - h0l) * t);
			R[i] += a * (h0r + (h1r - h0r) * t);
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

			if (!fetch(l, l->P + 2, x)) {
				l->under++;
				to_wait(l); /* the history holds while it fades */
				break;
			}
			l->P++;
			h0l = h1l;
			h0r = h1r;
			h1l = x[0];
			h1r = x[1];
		}
	}
	l->h[0][0] = h0l;
	l->h[0][1] = h0r;
	l->h[1][0] = h1l;
	l->h[1][1] = h1r;
	l->g0 += gs * (float)n; /* a segment: the rest of the block ramps on from here */
}
