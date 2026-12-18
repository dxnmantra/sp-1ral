/*
 * sp-1ll engine core (engine.h): beat clock, timeline + master loop, 4 voices streaming
 * IMA-ADPCM from a per-voice block cache with an earliest-deadline read scheduler and
 * admission, the home map + held layers (keys in, the vol pair window, cuts / cut sets /
 * 3-key solo, Play start / loop / latch / length / roll, Track setup reverse / half speed,
 * Function + Play hold stop, Function-alone power-off), snap, absolute faders with the
 * layer-switch glide, master volume, soft limiter and the LEDs.
 *
 * Determinism: inputs are events applied at a block start; time is the block index and the
 * frame counters derived from it; no clock, no RNG yet, no libm. Positions and the grid are
 * fixed point (Q32.32), audio is float with the same op order everywhere.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "engine.h"

enum { C_HOME, C_FN, C_PLAY, C_TRACK, C_MIX };
enum { A_LOOP = 1, A_LEN, A_ROLL };
enum { ST_EMPTY, ST_PEND, ST_READY };

#define TAP_BLOCKS     ENG_MS(250)   /* tap / hold split */
#define STOP_BLOCKS    ENG_MS(1000)  /* Function + Play hold: transport stop */
#define OFF_ARM_BLOCKS ENG_MS(3000)  /* Function alone, stopped: power-off arms */
#define OFF_BLOCKS     ENG_MS(4000)  /* ... then 1 s animation, release cancels */
#define AUTO_OFF       ENG_MS(600000) /* stopped and untouched 10 min */
#define VREP_FIRST     ENG_MS(500)   /* master volume repeat while held */
#define VREP_EVERY     ENG_MS(120)
#define GLIDE_MIN      1440          /* 30 ms, frames */
#define GLIDE_FLAT     4800          /* 100 ms, frames */
#define FREEZE_GLIDE   960           /* 20 ms after a rail freeze, frames */
#define THAW_BLOCKS    ENG_MS(60)    /* fader catch-up after a rail freeze */
#define HINT_AT        8             /* jump prefetch ranks like a block 8 ahead */
#define DEADBAND       2             /* of 1024 */
#define NOMINAL_BEAT   24000         /* frames: loop unit without a tempo (120 BPM) */
#define MVOL_STEPS     16
#define BLK_PER_S_Q16  (95u * 65536u + 3277u) /* 48000 / 505 blocks/s at 1.0x, Q16 */

#define TRACKS      0x000Fu
#define VOLS        ((1u << ENG_VDN) | (1u << ENG_VUP))
#define FREEZE_KEYS (TRACKS | (1u << ENG_PLAY) | VOLS) /* rail sag: faders hold */
#define CTX_KEYS    (TRACKS | (1u << ENG_PLAY) | (1u << ENG_RWD) | (1u << ENG_FWD) | (1u << ENG_FN))

/* ---- queues (one producer each) ---- */

static bool q_put(struct eng_q *q, struct eng_ev ev)
{
	unsigned h = atomic_load_explicit(&q->head, memory_order_relaxed);
	unsigned t = atomic_load_explicit(&q->tail, memory_order_acquire);

	if (h - t >= ENG_QLEN) {
		return false;
	}
	q->ev[h % ENG_QLEN] = ev;
	atomic_store_explicit(&q->head, h + 1, memory_order_release);
	return true;
}

static bool q_get(struct eng_q *q, struct eng_ev *ev)
{
	unsigned t = atomic_load_explicit(&q->tail, memory_order_relaxed);
	unsigned h = atomic_load_explicit(&q->head, memory_order_acquire);

	if (t == h) {
		return false;
	}
	*ev = q->ev[t % ENG_QLEN];
	atomic_store_explicit(&q->tail, t + 1, memory_order_release);
	return true;
}

bool eng_post_input(struct eng *e, struct eng_ev ev)
{
	return q_put(&e->qin, ev);
}

bool eng_post_io(struct eng *e, struct eng_ev ev)
{
	return q_put(&e->qio, ev);
}

/* ---- small helpers ---- */

static void ramp_to(struct eng_ramp *r, float tgt, uint32_t len)
{
	r->tgt = tgt;
	r->left = len ? len : 1;
	r->dv = (tgt - r->v) / (float)r->left;
}

/* Use r->v for this sample first, then step: after `len` samples v == tgt exactly. */
static void ramp_step(struct eng_ramp *r)
{
	if (r->left) {
		r->v = --r->left ? r->v + r->dv : r->tgt;
	}
}

static float clampf(float x, float lo, float hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

static int popcount4(unsigned m)
{
	return (m & 1) + (m >> 1 & 1) + (m >> 2 & 1) + (m >> 3 & 1);
}

static bool down(const struct eng *e, int k)
{
	return e->keys & (1u << k);
}

/* ---- tempo, grid, snap ---- */

/* Master beat in output frames, Q32.32; 0 = no tempo. */
static uint64_t beat_q(const struct eng *e)
{
	uint32_t bpm = e->have_song ? e->song.bpm : 0;

	if (!bpm) {
		return 0;
	}
	uint64_t n = (uint64_t)2880000u << 32; /* 60 s x 48 kHz, x 2^16 for bpm Q16.16 */
	uint64_t q1 = n / bpm, q2 = ((n % bpm) << 16) / bpm;
	uint64_t b = q1 << 16 | (q2 & 0xFFFFu);

	return e->cfg.speed_q16 == 65536u ? b : (b / e->cfg.speed_q16) << 16;
}

/* Grid step (Q32.32 master frames) of division g, from a beat. */
static uint64_t div_step(uint64_t beat, int g)
{
	static const uint8_t num[ENG_GRIDS] = {1, 1, 1, 1, 2, 1, 1, 1};
	static const uint8_t den[ENG_GRIDS] = {1, 2, 4, 8, 3, 3, 6, 12};

	return beat / den[g] * num[g];
}

/* Snap grid for trigger actions: 0 = act at the press (snap off, or no tempo). */
static uint64_t snap_step(const struct eng *e)
{
	return e->cfg.snap_on && e->beat_q ? div_step(e->beat_q, e->cfg.snap_grid) : 0;
}

/* Fire point (master frame) of a trigger action pressed at master frame raw; *anchor = the
 * grid point it counts as. A press within the late window after a point fires at once.
 */
static int64_t snap(const struct eng *e, int64_t raw, int64_t *anchor)
{
	uint64_t st = snap_step(e);

	if (!st) {
		*anchor = raw;
		return raw;
	}
	int64_t w = (int64_t)e->cfg.late_ms * 48;
	int64_t half = (int64_t)(st >> 33);
	int64_t x = (int64_t)((uint64_t)raw << 32) - (int64_t)e->g0_q;
	int64_t k = x >= 0 ? x / (int64_t)st : -1 - (-x - 1) / (int64_t)st;
	int64_t gq = (int64_t)e->g0_q + k * (int64_t)st;
	int64_t gp = gq >> 32;

	if (raw - gp <= (w < half ? w : half)) {
		*anchor = gp;
		return raw;
	}
	*anchor = (gq + (int64_t)st) >> 32;
	return *anchor;
}

/* End (output frame) of a layer-switch glide whose first move lands at this block. */
static uint64_t glide_end(const struct eng *e)
{
	uint64_t t0 = e->T;

	if (!e->beat_q || !e->playing) {
		return t0 + GLIDE_FLAT; /* no tempo (or no running clock): 100 ms flat */
	}
	uint64_t st;

	if (e->cfg.snap_on && (e->song.tflags & 0x01u)) {
		st = div_step(e->beat_q, ENG_G16);
	} else { /* the division closest to 0.1 s */
		int best = ENG_G16;
		int64_t bd = INT64_MAX;

		for (int g = 0; g < ENG_GRIDS; g++) {
			int64_t d = (int64_t)(div_step(e->beat_q, g) >> 32) - GLIDE_FLAT;

			d = d < 0 ? -d : d;
			if (d < bd) {
				bd = d;
				best = g;
			}
		}
		st = div_step(e->beat_q, best);
	}
	int64_t m = e->M + GLIDE_MIN;
	int64_t x = (int64_t)((uint64_t)m << 32) - (int64_t)e->g0_q;
	int64_t k = x >= 0 ? (x + (int64_t)st - 1) / (int64_t)st : -((-x) / (int64_t)st);
	int64_t g = ((int64_t)e->g0_q + k * (int64_t)st) >> 32;

	if (g < m) { /* rounding of the Q32.32 point: never sooner than 30 ms */
		g = ((int64_t)e->g0_q + (k + 1) * (int64_t)st) >> 32;
	}
	return t0 + (uint64_t)(g - e->M);
}

/* Loop length in song frames. */
static int64_t loop_len(const struct eng *e, int ex)
{
	uint64_t b = e->beat_q ? e->beat_q : (uint64_t)NOMINAL_BEAT << 32;
	uint64_t master = ex >= 0 ? b << ex : b >> -ex;

	/* master frames -> song frames: x speed (ratio) */
	return (int64_t)(((master >> 16) * (e->inc_q >> 16)) >> 32);
}

static int loop_emax(const struct eng *e)
{
	int bars4 = 4 * e->song.beats_per_bar, x = 0;

	while ((2 << x) <= bars4) {
		x++;
	}
	return x; /* longest 2^x beats within 4 bars */
}

/* ---- voices: block cache, fetch, resampler ---- */

static uint64_t voice_inc(const struct eng *e, int n)
{
	return e->slot[n].half ? e->inc_q >> 1 : e->inc_q;
}

static bool aligned(const struct eng *e, int n)
{
	return !e->slot[n].rev && !e->slot[n].half;
}

static int cache_slot(const struct eng_voice *v, int32_t b)
{
	for (int i = 0; i < ENG_CACHE; i++) {
		if (v->tag[i] == b && v->st[i] != ST_EMPTY) {
			return i;
		}
	}
	return -1;
}

static bool fetch(struct eng *e, struct eng_voice *v, int64_t f, float *x)
{
	if (f < 0 || f >= (int64_t)e->song.frames) {
		x[0] = x[1] = 0.0f;
		return true;
	}
	int32_t b = (int32_t)(f / ENG_FPB);

	if (b != v->dec_id) {
		int s = cache_slot(v, b);

		if (s < 0 || v->st[s] != ST_READY) {
			return false;
		}
		if (adpcm_decode(v->blk[s], v->dec) != 0) {
			memset(v->dec, 0, sizeof(v->dec));
		}
		v->dec_id = b;
	}
	int k = (int)(f - (int64_t)b * ENG_FPB);

	x[0] = (float)v->dec[2 * k];
	x[1] = (float)v->dec[2 * k + 1];
	return true;
}

static void under_start(struct eng *e, struct eng_voice *v)
{
	if (!v->under) {
		v->under = true;
		v->ufd = -1.0f / ENG_BLOCK;
		if (e->playing) {
			e->underruns++;
			e->flash_under = e->blk + ENG_MS(60);
		}
	}
}

/* Fill the history around ipos; false (underrun) if a block is missing. */
static bool reprime(struct eng *e, struct eng_voice *v, int64_t pos, uint32_t frac)
{
	float x[4][2];

	v->ipos = pos;
	v->frac = frac;
	for (int i = 0; i < 4; i++) {
		if (!fetch(e, v, pos + (i - 1) * v->dir, x[i])) {
			under_start(e, v);
			return false;
		}
	}
	memcpy(v->h, x, sizeof(x));
	if (v->under) {
		v->under = false;
		v->ufd = 1.0f / ENG_BLOCK;
	}
	return true;
}

/* One output sample's advance of a voice (aligned voices wrap with the master loop). */
static void advance(struct eng *e, int n, uint64_t inc)
{
	struct eng_voice *v = &e->voice[n];
	uint64_t acc = (uint64_t)v->frac + inc;
	uint32_t steps = (uint32_t)(acc >> 32);

	v->frac = (uint32_t)acc;
	while (steps--) {
		v->ipos += v->dir;
		if (e->loop_on && aligned(e, n) && v->ipos >= e->lz) {
			(void)reprime(e, v, v->ipos - (e->lz - e->la), v->frac);
			continue;
		}
		if (v->under) {
			continue;
		}
		memmove(v->h[0], v->h[1], sizeof(v->h[0]) * 3);
		if (!fetch(e, v, v->ipos + 2 * v->dir, v->h[3])) {
			under_start(e, v);
		}
	}
}

/* 4-point, 3rd-order Hermite; t = 0 gives x1 exactly. */
static float hermite(float x0, float x1, float x2, float x3, float t)
{
	float c1 = 0.5f * (x2 - x0);
	float c2 = x0 - 2.5f * x1 + 2.0f * x2 - 0.5f * x3;
	float c3 = 0.5f * (x3 - x0) + 1.5f * (x1 - x2);

	return ((c3 * t + c2) * t + c1) * t + x1;
}

/* The play path of a voice: the source blocks it needs next, in order (loop wrap for
 * aligned voices). Returns the count.
 */
static int path(const struct eng *e, int n, int32_t *pb, int max)
{
	const struct eng_voice *v = &e->voice[n];
	bool lp = e->loop_on && aligned(e, n);
	int64_t f = v->ipos - v->dir; /* h[0] */
	int cnt = 0;

	if (f < 0 && v->dir > 0) {
		f = 0; /* the song's first frames: h[0] is silence before the start */
	}

	for (int guard = 0; cnt < max && guard < 2 * max; guard++) {
		if (f < 0 || f >= (int64_t)e->song.frames) {
			break;
		}
		int32_t b = (int32_t)(f / ENG_FPB);
		bool dup = false;

		for (int i = 0; i < cnt; i++) {
			dup |= pb[i] == b;
		}
		if (!dup) {
			pb[cnt++] = b;
		} else if (lp) {
			break; /* the loop is all on the path */
		}
		if (v->dir > 0) {
			f = ((int64_t)b + 1) * ENG_FPB;
			if (lp && f >= e->lz) {
				f = e->la;
			}
		} else {
			f = (int64_t)b * ENG_FPB - 1;
		}
	}
	return cnt;
}

/* Jump prefetch while a Track setup is held: the blocks the voice plays right after the
 * drop (the song timeline when it rejoins, else the same place in its new direction).
 */
static int hint(const struct eng *e, int n, int32_t *pb)
{
	const struct eng_slot *s = &e->slot[n];
	bool rev = s->rev ^ s->prev, half = s->half ^ s->phalf;

	if (!s->setup || (rev == s->rev && half == s->half)) {
		return 0;
	}
	bool join = !rev && !half;
	int64_t base = join ? e->S : e->voice[n].ipos;
	int dir = rev ? -1 : 1, cnt = 0;

	static const int8_t ord[ENG_CACHE - ENG_PATH] = {0, 1, -1, 2}; /* fits beside the path */

	for (int k = 0; k < ENG_CACHE - ENG_PATH; k++) {
		int64_t f = base + (int64_t)ord[k] * dir * ENG_FPB;

		if (f >= 0 && f < (int64_t)e->song.frames) {
			pb[cnt++] = (int32_t)(f / ENG_FPB);
		}
	}
	return cnt;
}

static bool in_list(const int32_t *pb, int cnt, int32_t b)
{
	for (int i = 0; i < cnt; i++) {
		if (pb[i] == b) {
			return true;
		}
	}
	return false;
}

/* Earliest deadline first: the voice whose first missing path block comes soonest (in
 * output frames at its speed), then a run of up to ENG_READ_MAX contiguous blocks.
 */
static void schedule(struct eng *e)
{
	int32_t pb[ENG_SLOTS][ENG_CACHE];
	int cnt[ENG_SLOTS], npath[ENG_SLOTS] = {0};
	int best = -1, bk = 0;
	uint64_t bd = UINT64_MAX;

	if (e->rd.busy || !e->have_song) {
		return;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		cnt[n] = 0;
		if (!e->voice[n].blocks) {
			continue;
		}
		npath[n] = cnt[n] = path(e, n, pb[n], ENG_PATH);
		int h = hint(e, n, pb[n] + cnt[n]);
		int all = cnt[n] + h;

		/* the first missing block of the path, and of the jump prefetch */
		for (int part = 0; part < 2; part++) {
			for (int k = part ? cnt[n] : 0; k < (part ? all : cnt[n]); k++) {
				if (cache_slot(&e->voice[n], pb[n][k]) >= 0) {
					continue;
				}
				uint64_t inc = voice_inc(e, n) >> 16;
				uint64_t d = part ? (uint64_t)(HINT_AT + k - cnt[n]) * ENG_FPB
						  : ((uint64_t)k * ENG_FPB << 16) / (inc ? inc : 1);

				if (d < bd) {
					bd = d;
					best = n;
					bk = k;
				}
				break;
			}
		}
		cnt[n] = all;
	}
	if (best < 0) {
		return;
	}
	struct eng_voice *v = &e->voice[best];
	int32_t first = pb[best][bk];
	int run = 1;

	while (run < ENG_READ_MAX && bk + run < npath[best] &&
	       pb[best][bk + run] == first + run * v->dir &&
	       cache_slot(v, pb[best][bk + run]) < 0) {
		run++;
	}
	/* free cache slots: empty, or ready and off the path (never the decoded block) */
	int got = 0;

	for (int i = 0; i < ENG_CACHE && got < run; i++) {
		if (v->st[i] == ST_EMPTY ||
		    (v->st[i] == ST_READY && !in_list(pb[best], cnt[best], v->tag[i]))) {
			e->rd.slot[got++] = (uint8_t)i;
		}
	}
	if (!got) {
		return;
	}
	run = got;
	int32_t lo = v->dir > 0 ? first : first - (run - 1);

	for (int i = 0; i < run; i++) {
		uint8_t s = e->rd.slot[i];

		v->tag[s] = lo + i;
		v->st[s] = ST_PEND;
		if (v->dec_id == lo + i) {
			v->dec_id = -1;
		}
	}
	e->rd.busy = true;
	e->rd.voice = (uint8_t)best;
	e->rd.n = (uint8_t)run;
	e->port.read(e->port.ctx, v->lba + (uint32_t)lo, (uint32_t)run, &e->rbuf[0][0]);
}

static void read_done(struct eng *e, bool ok)
{
	struct eng_voice *v = &e->voice[e->rd.voice];

	if (!e->rd.busy) {
		return;
	}
	for (int i = 0; i < e->rd.n; i++) {
		uint8_t s = e->rd.slot[i];

		if (ok) {
			memcpy(v->blk[s], e->rbuf[i], 512);
		}
		v->st[s] = ok ? ST_READY : ST_EMPTY;
		v->tag[s] = ok ? v->tag[s] : -1;
	}
	e->read_errors += !ok;
	e->reads++;
	e->rd.busy = false;
	e->rd.done = true;
}

/* Admission: sum of 95 blk/s x speed over the voices <= 0.6 x capacity. */
static bool admit(const struct eng *e, int n, bool half)
{
	uint64_t sum = 0;

	for (int i = 0; i < ENG_SLOTS; i++) {
		if (!e->voice[i].blocks) {
			continue;
		}
		bool h = i == n ? half : e->slot[i].half;
		uint64_t sp = (h ? e->inc_q >> 1 : e->inc_q) >> 16; /* Q16 */

		sum += (uint64_t)BLK_PER_S_Q16 * sp >> 16;
	}
	return sum * 10 <= (uint64_t)e->capacity * 6 * 65536u;
}

static void nack(struct eng *e)
{
	e->nacks++;
	e->flash_nack = e->blk + ENG_MS(320);
}

/* ---- transport, loop ---- */

static void reprime_aligned(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->voice[n].blocks && aligned(e, n)) {
			(void)reprime(e, &e->voice[n], e->S, e->sfrac);
		}
	}
}

static void transport(struct eng *e, bool on)
{
	if (on == e->playing) {
		return;
	}
	e->playing = on;
	ramp_to(&e->tg, on ? 1.0f : 0.0f, ENG_BLOCK);
	if (on && !e->started) {
		/* master frame 0 = the timeline here: grid origin = the downbeat's phase */
		e->started = true;
		e->M = 0;
		if (e->beat_q) {
			int64_t d = ((int64_t)e->song.downbeat - e->S) * 65536 /
				    (int64_t)(e->inc_q >> 16);
			int64_t x = (int64_t)((uint64_t)(d < 0 ? -d : d) << 32) %
				    (int64_t)e->beat_q;

			e->g0_q = (uint64_t)(d < 0 && x ? (int64_t)e->beat_q - x : x);
		}
	}
	if (!on) {
		e->npend = 0;
	}
	if (e->port.playing) {
		e->port.playing(e->port.ctx, on);
	}
}

static void loop_off(struct eng *e)
{
	e->loop_on = false;
	e->loop_latch = false;
}

/* Apply a trigger action at the current sample (M = e->M + off). */
static void act(struct eng *e, uint8_t a, int8_t arg, int64_t anchor, int off)
{
	int64_t m = e->M + off;

	if (a == A_LOOP) {
		int64_t back = (int64_t)(((uint64_t)(m - anchor) * (e->inc_q >> 16)) >> 16);

		e->la = e->S - back;
		e->lz = e->la + loop_len(e, e->loop_e);
		e->loop_on = true;
		e->flash_fire = e->blk + ENG_MS(40);
		return;
	}
	if (a == A_LEN) {
		int ex = e->loop_e + arg;

		if (ex < -5 || ex > loop_emax(e)) {
			return;
		}
		e->loop_e = (int8_t)ex;
		e->flash_fire = e->blk + ENG_MS(40);
		if (e->loop_on) {
			int64_t len = loop_len(e, ex);

			e->lz = e->la + len;
			if (e->S >= e->lz) {
				e->S = e->la + (e->S - e->la) % len;
				reprime_aligned(e);
			}
		}
		return;
	}
	if (a == A_ROLL && e->loop_on) {
		int64_t d = (e->lz - e->la) * arg;

		if (e->la + d < 0 || e->lz + d > (int64_t)e->song.frames) {
			nack(e);
			return;
		}
		e->la += d;
		e->lz += d;
		e->S += d;
		reprime_aligned(e);
		e->flash_fire = e->blk + ENG_MS(40);
	}
}

/* A trigger action pressed at master frame raw: now (late window, snap off) or queued. */
static void trigger(struct eng *e, uint8_t a, int8_t arg, int64_t raw)
{
	int64_t anchor, at;

	if (!e->playing) {
		if (a == A_LEN) {
			act(e, a, arg, raw, 0);
		}
		return;
	}
	at = snap(e, raw, &anchor);
	if (at <= e->M || e->npend == ENG_PEND) {
		act(e, a, arg, anchor, 0);
		return;
	}
	e->pend[e->npend++] = (struct eng_pend){.act = a, .arg = arg, .at = at, .anchor = anchor};
}

static void unqueue(struct eng *e, uint8_t a)
{
	int k = 0;

	for (int i = 0; i < e->npend; i++) {
		if (e->pend[i].act != a) {
			e->pend[k++] = e->pend[i];
		}
	}
	e->npend = (uint8_t)k;
}

/* ---- controls ---- */

static void update_mutes(struct eng *e)
{
	unsigned held = e->keys & TRACKS;
	int solo = popcount4(held) == 3 ? __builtin_ctz(~held & TRACKS) : -1;

	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		float want = n == solo || !(s->cut || s->setup) ? 1.0f : 0.0f;

		if (s->mute.tgt != want) {
			ramp_to(&s->mute, want, ENG_BLOCK); /* silent by the end of this block */
		}
	}
}

/* Track setup drop: toggles chosen while held apply now (reverse, half speed). */
static void drop(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	struct eng_voice *v = &e->voice[n];
	bool rev = s->rev ^ s->prev, half = s->half ^ s->phalf;

	s->prev = s->phalf = false;
	if (rev == s->rev && half == s->half) {
		return;
	}
	if (half != s->half && !admit(e, n, half)) {
		nack(e);
		return;
	}
	bool was = aligned(e, n);
	/* continuous position, Q32.32 */
	int64_t p = (int64_t)((uint64_t)v->ipos << 32) + (int64_t)v->frac * v->dir;

	s->rev = rev;
	s->half = half;
	v->dir = rev ? -1 : 1;
	if (!v->blocks) {
		return;
	}
	if (aligned(e, n) && !was) {
		(void)reprime(e, v, e->S, e->sfrac); /* rejoin the song's timeline */
		return;
	}
	/* same place, new direction: h[1] = floor in the new direction */
	int64_t ip = v->dir > 0 ? p >> 32 : -((-p) >> 32);
	uint32_t fr = (uint32_t)((p - (int64_t)((uint64_t)ip << 32)) * v->dir);

	(void)reprime(e, v, ip, fr);
}

static void track_key(struct eng *e, int n, bool dn)
{
	struct eng_slot *s = &e->slot[n];

	if (dn) {
		s->pre = s->cut;
		s->cut = !s->cut;
		s->tdown = e->blk;
		s->setup = false;
	} else if (s->setup) {
		s->cut = false; /* a setup key never latches the cut */
		s->setup = false;
		drop(e, n);
	} else if (e->blk - s->tdown >= TAP_BLOCKS) {
		s->cut = s->pre; /* hold = momentary */
	}
	update_mutes(e);
}

static void master_step(struct eng *e, int d)
{
	int m = e->mvol + d;

	e->mvol = (uint8_t)(m < 0 ? 0 : m > MVOL_STEPS ? MVOL_STEPS : m);
	ramp_to(&e->master, (float)e->mvol / MVOL_STEPS, ENG_BLOCK);
	e->show_vol = e->blk + ENG_MS(1000);
}

/* A single vol press, after the pair window (raw = its press block). */
static void vol_fire(struct eng *e, int up, uint32_t raw)
{
	if (e->ctx == C_HOME) {
		master_step(e, up ? 1 : -1);
		e->vrep = true;
		e->vrep_at = raw + VREP_FIRST;
	} else if (e->ctx == C_PLAY) {
		trigger(e, A_LEN, up ? 1 : -1, e->M - (int64_t)(e->blk - raw) * ENG_BLOCK);
	} else if (e->ctx == C_TRACK && popcount4(e->keys & TRACKS) == 1) {
		struct eng_slot *s = &e->slot[__builtin_ctz(e->keys & TRACKS)];

		if (up) {
			s->prev = !s->prev;
		} else {
			s->phalf = !s->phalf;
		}
		s->setup = true;
		update_mutes(e);
	}
}

static void vol_key(struct eng *e, int up, bool dn)
{
	if (e->vswallow) {
		if (!(e->keys & VOLS)) {
			e->vswallow = false; /* both up: vol keys act again */
		}
		return;
	}
	if (dn) {
		if ((e->keys & VOLS) == VOLS) { /* the pair: no single action, ever */
			e->vpend[0] = e->vpend[1] = 0;
			e->vrep = false;
			e->vswallow = true;
			return;
		}
		e->vpend[up] = e->blk + 1;
		e->vraw[up] = e->blk;
		return;
	}
	if (e->vpend[up]) { /* released inside the window: no pair can form any more */
		e->vpend[up] = 0;
		vol_fire(e, up, e->vraw[up]);
	}
	e->vrep = false;
}

static void play_key(struct eng *e, bool dn)
{
	if (dn) {
		if (!e->playing) {
			transport(e, true); /* start: never snapped */
			e->play_at = 0;
			return;
		}
		if (e->loop_on && e->loop_latch) {
			loop_off(e); /* a latched loop: this press releases it */
			e->play_at = 0;
			return;
		}
		e->play_at = e->blk + 1;
		e->loop_latch = false;
		trigger(e, A_LOOP, 0, e->M);
		return;
	}
	if (!e->play_at) {
		return;
	}
	e->play_at = 0;
	if (e->blk - e->kdown[ENG_PLAY] < TAP_BLOCKS) {
		e->loop_latch = true; /* tap latches (a pending start stays queued) */
	} else {
		unqueue(e, A_LOOP); /* hold = momentary: release ends it */
		loop_off(e);
	}
}

static void layer_home(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->slot[n].wait = true;
		e->slot[n].glide = false;
		e->slot[n].fref = e->fpos[n];
	}
}

static void on_key(struct eng *e, int k, bool dn)
{
	unsigned bit = 1u << k;

	if (dn == !!(e->keys & bit)) {
		return;
	}
	bool frozen = e->keys & FREEZE_KEYS;

	e->keys = dn ? e->keys | bit : e->keys & ~bit;
	e->touched_at = e->blk;
	if (dn) {
		e->kdown[k] = e->blk;
		if (e->ctx == C_FN && k != ENG_FN) {
			e->fn_touched = true;
		}
	}
	if (dn && e->ctx == C_HOME && (bit & CTX_KEYS)) {
		e->ctx = k == ENG_FN     ? C_FN
			 : k == ENG_PLAY ? C_PLAY
			 : k <= ENG_T4   ? C_TRACK
					 : C_MIX; /* rocker: mix-in (nothing to cue yet) */
		if (k == ENG_FN) {
			e->fn_at = e->blk;
			e->fn_touched = false;
		}
	}
	if (k == ENG_VUP || k == ENG_VDN) {
		vol_key(e, k == ENG_VUP, dn);
	} else if (k <= ENG_T4) {
		if (e->ctx == C_TRACK) {
			track_key(e, k, dn);
		}
	} else if (k == ENG_PLAY) {
		if (e->ctx == C_PLAY) {
			play_key(e, dn);
		} else if (e->ctx == C_FN) {
			e->stop_at = dn && e->playing ? e->blk + STOP_BLOCKS : 0;
		}
	} else if ((k == ENG_RWD || k == ENG_FWD) && dn && e->ctx == C_PLAY) {
		trigger(e, A_ROLL, k == ENG_FWD ? 1 : -1, e->M); /* loop roll */
	}
	if (!(e->keys & CTX_KEYS) && e->ctx != C_HOME) {
		if (e->ctx == C_FN || e->ctx == C_MIX) {
			layer_home(e); /* faders meant something else there */
		}
		e->ctx = C_HOME;
		e->stop_at = 0;
	}
	if (frozen && !(e->keys & FREEZE_KEYS)) {
		e->thaw_at = e->blk + 1; /* faders read again: the first catch-up glides 20 ms */
	}
}

static void on_fader(struct eng *e, int n, uint16_t val)
{
	struct eng_slot *s = &e->slot[n];
	float x = (float)val / 1023.0f;
	bool first = e->fpos[n] == 0xFFFFu;

	e->fpos[n] = val;
	if (first) { /* the first reading sets the volume, no glide */
		s->vol.v = s->vol.tgt = x;
		s->vol.left = 0;
		s->fref = s->ftouch = val;
		return;
	}
	if (val >= s->ftouch + DEADBAND || val + DEADBAND <= s->ftouch) {
		s->ftouch = val; /* a move, not drift: counts as a touch */
		e->touched_at = e->blk;
		e->fn_touched |= e->ctx == C_FN;
	}
	if (e->ctx == C_FN) {
		return; /* flavor macros: a later phase */
	}
	if (e->ctx == C_MIX) {
		return; /* mix-in crossfades: a later phase */
	}
	if (s->wait) {
		int d = (int)val - (int)s->fref;

		if (d < DEADBAND && d > -DEADBAND) {
			return;
		}
		s->wait = false;
		s->glide = true;
		s->glide_end = glide_end(e);
	}
	if (s->glide && e->T < s->glide_end) {
		ramp_to(&s->vol, x, (uint32_t)(s->glide_end - e->T));
		return;
	}
	s->glide = false;
	bool thaw = e->thaw_at && e->blk + 1 - e->thaw_at <= THAW_BLOCKS;

	ramp_to(&s->vol, x, thaw ? FREEZE_GLIDE : ENG_BLOCK);
}

static void apply(struct eng *e, const struct eng_ev *ev)
{
	if (e->port.trace) {
		e->port.trace(e->port.ctx, e->blk, ev);
	}
	switch (ev->type) {
	case ENG_EV_KEY:
		if (ev->a < ENG_KEYS) {
			on_key(e, ev->a, ev->v != 0);
		}
		break;
	case ENG_EV_FADER:
		if (ev->a < ENG_SLOTS) {
			on_fader(e, ev->a, ev->v > 1023 ? 1023 : ev->v);
		}
		break;
	case ENG_EV_READ:
		read_done(e, ev->v != 0);
		break;
	case ENG_EV_RATE:
		e->capacity = ev->v ? ev->v : e->capacity;
		break;
	default:
		break;
	}
}

/* Per-block timers: pair windows, repeats, Function holds. */
static void tick(struct eng *e)
{
	for (int up = 0; up < 2; up++) {
		if (e->vpend[up] && e->blk - e->vraw[up] >= e->cfg.pair_blocks) {
			e->vpend[up] = 0;
			vol_fire(e, up, e->vraw[up]);
		}
	}
	if (e->vrep && e->ctx == C_HOME && (int32_t)(e->blk - e->vrep_at) >= 0) {
		master_step(e, down(e, ENG_VUP) ? 1 : -1);
		e->vrep_at += VREP_EVERY;
	}
	if (e->stop_at && (!down(e, ENG_FN) || !down(e, ENG_PLAY))) {
		e->stop_at = 0; /* released before 1 s: nothing */
	}
	if (e->stop_at && e->blk >= e->stop_at) {
		e->stop_at = 0;
		transport(e, false);
	}
	e->off_armed = false;
	if (e->ctx == C_FN && e->keys == (1u << ENG_FN) && !e->playing && !e->fn_touched) {
		uint32_t held = e->blk - e->fn_at;

		e->off_armed = held >= OFF_ARM_BLOCKS;
		if (held == OFF_BLOCKS && e->port.poweroff) {
			e->port.poweroff(e->port.ctx);
		}
	}
	if (!e->playing && e->blk - e->touched_at == AUTO_OFF && e->port.poweroff) {
		e->port.poweroff(e->port.ctx);
	}
}

/* ---- LEDs ---- */

static uint16_t duty(float b)
{
	return (uint16_t)(clampf(b, 0.0f, 1.0f) * clampf(b, 0.0f, 1.0f) * 1023.0f + 0.5f);
}

static void leds(struct eng *e)
{
	uint16_t *L = e->led;
	uint32_t t = e->blk;
	float beat_phase = 0.0f;
	int beat = 0;

	/* Track row: slot levels (default for every context) */
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		float b = s->vol.v * s->mute.tgt;

		if (s->rev || s->half) { /* not clean: breathes at 1 Hz */
			uint32_t p = t % 500;

			b *= 0.3f + 0.7f * (float)(p < 250 ? p : 500 - p) / 250.0f;
		}
		if (e->cfg.pickup_hint && s->wait && e->fpos[n] != 0xFFFFu) {
			int d = (int)e->fpos[n] - (int)(s->vol.v * 1023.0f);

			if ((d > 31 || d < -31) && t % 250 < 125) {
				b *= 0.7f;
			}
		}
		L[n] = duty(b);
	}
	if (e->playing || e->started) {
		uint64_t bq = e->beat_q ? e->beat_q : (uint64_t)NOMINAL_BEAT << 32;
		int64_t x = (int64_t)((uint64_t)e->M << 32) - (int64_t)e->g0_q;

		if (x < 0) {
			x += (int64_t)bq * 64;
		}
		beat = (int)((uint64_t)x / bq % e->song.beats_per_bar);
		beat_phase = (float)((uint64_t)x % bq) / (float)bq;
	}
	for (int i = 0; i < 4; i++) {
		L[4 + i] = 0;
	}
	if (e->ctx == C_FN) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = e->playing && beat % 4 == i ? 1023 : duty(0.15f);
		}
		for (int n = 0; n < ENG_SLOTS; n++) {
			L[n] = 0; /* macro amount: dry */
		}
	} else if (e->ctx == C_PLAY) {
		int len = e->loop_e <= -2 ? 1 : e->loop_e <= 0 ? 2
			  : (1 << e->loop_e) <= e->song.beats_per_bar ? 3 : 4;

		for (int i = 0; i < len; i++) {
			L[4 + i] = 1023;
		}
	} else if (e->ctx == C_TRACK && popcount4(e->keys & TRACKS) == 1) {
		int n = __builtin_ctz(e->keys & TRACKS);
		const struct eng_slot *s = &e->slot[n];

		L[n] = 0;
		L[4] = (s->rev ^ s->prev) ? 1023 : 0;
		L[5] = (s->half ^ s->phalf) ? 1023 : 0;
	} else if (e->ctx == C_MIX) {
		for (int n = 0; n < ENG_SLOTS; n++) {
			L[n] = duty(0.2f);
		}
	} else if (e->playing) {
		if (e->loop_on) {
			for (int i = 0; i < 4; i++) {
				L[4 + i] = beat % 4 == i ? 0 : 1023;
			}
		} else if (beat == 0 && beat_phase < 0.125f) {
			for (int i = 0; i < 4; i++) {
				L[4 + i] = 1023;
			}
		} else {
			L[4 + beat % 4] = 1023;
		}
	}
	/* global states, lowest first */
	if (e->npend) { /* snap pending: the Play row inverts until the fire flash */
		for (int i = 0; i < 4; i++) {
			L[4 + i] = L[4 + i] ? 0 : duty(0.6f);
		}
	}
	if ((int32_t)(e->flash_fire - t) > 0) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = 1023;
		}
	}
	if ((int32_t)(e->flash_under - t) > 0) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = 1023;
		}
	}
	if ((int32_t)(e->show_vol - t) > 0 && e->ctx == C_HOME) {
		float lv = (float)e->mvol / MVOL_STEPS * 4.0f;

		for (int i = 0; i < 4; i++) { /* bottom up: Play 4 = first quarter */
			L[7 - i] = duty(clampf(lv - (float)i, 0.0f, 1.0f));
		}
	}
	if (e->stop_at) { /* Play row fills over 1 s */
		uint32_t done = STOP_BLOCKS - (e->stop_at - t);

		for (int i = 0; i < 4; i++) {
			L[4 + i] = done * 4 >= (uint32_t)i * STOP_BLOCKS ? 1023 : 0;
		}
	}
	if ((int32_t)(e->flash_nack - t) > 0) { /* all 8 double flash */
		uint32_t p = (e->flash_nack - t) / ENG_MS(80);

		for (int i = 0; i < 8; i++) {
			L[i] = p % 2 ? 1023 : 0;
		}
	}
	if (e->off_armed) { /* sweep down over 1 s, release cancels */
		uint32_t lit = 8 - (e->blk - e->fn_at - OFF_ARM_BLOCKS) * 8 / (OFF_BLOCKS - OFF_ARM_BLOCKS);

		for (int i = 0; i < 8; i++) {
			int order = i < 4 ? 4 + i : i - 4; /* Play 1..4 first, then Track 1..4 */

			L[i] = (uint32_t)order < lit ? 1023 : 0;
		}
	}
}

/* ---- render ---- */

static void soft_limit(float *x)
{
	const float t = 0.8f;
	float a = *x < 0.0f ? -*x : *x;

	if (a > t) {
		a = t + (a - t) / (1.0f + (a - t) / (1.0f - t));
		*x = *x < 0.0f ? -a : a;
	}
}

static void render_seg(struct eng *e, int s0, int s1, float (*g)[ENG_BLOCK], float *L, float *R,
		       bool run)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_voice *v = &e->voice[n];

		if (!v->blocks) {
			continue;
		}
		uint64_t inc = voice_inc(e, n);

		for (int i = s0; i < s1; i++) {
			float t = (float)v->frac * (1.0f / 4294967296.0f);
			float gg = g[n][i] * v->uf;

			if (gg != 0.0f && v->frac == 0) { /* on a source frame (1.0x): exact, cheap */
				L[i] += gg * v->h[1][0];
				R[i] += gg * v->h[1][1];
			} else if (gg != 0.0f) {
				L[i] += gg * hermite(v->h[0][0], v->h[1][0], v->h[2][0], v->h[3][0], t);
				R[i] += gg * hermite(v->h[0][1], v->h[1][1], v->h[2][1], v->h[3][1], t);
			}
			v->uf = clampf(v->uf + v->ufd, 0.0f, 1.0f);
			if (run) {
				advance(e, n, inc);
			}
		}
	}
	if (!run) {
		return;
	}
	for (int i = s0; i < s1; i++) {
		uint64_t acc = (uint64_t)e->sfrac + e->inc_q;

		e->sfrac = (uint32_t)acc;
		e->S += (int64_t)(acc >> 32);
		if (e->loop_on && e->S >= e->lz) {
			e->S -= e->lz - e->la;
		}
	}
}

void eng_render(struct eng *e, int16_t *out)
{
	struct eng_ev ev;
	float g[ENG_SLOTS][ENG_BLOCK], L[ENG_BLOCK] = {0}, R[ENG_BLOCK] = {0}, mg[ENG_BLOCK];

	while (q_get(&e->qin, &ev)) {
		apply(e, &ev);
	}
	while (q_get(&e->qio, &ev)) {
		apply(e, &ev);
	}
	tick(e);
	for (int n = 0; n < ENG_SLOTS; n++) { /* recover from underruns at a block start */
		struct eng_voice *v = &e->voice[n];

		if (v->blocks && v->under) {
			(void)reprime(e, v, v->ipos, v->frac);
		}
	}
	/* per-sample gains: transport x fader^2 x mute x trim; master^2 */
	for (int i = 0; i < ENG_BLOCK; i++) {
		float tg = e->tg.v;

		ramp_step(&e->tg);
		for (int n = 0; n < ENG_SLOTS; n++) {
			struct eng_slot *s = &e->slot[n];

			g[n][i] = tg * s->vol.v * s->vol.v * s->mute.v * e->voice[n].trim;
			ramp_step(&s->vol);
			ramp_step(&s->mute);
		}
		mg[i] = e->master.v * e->master.v;
		ramp_step(&e->master);
	}
	bool run = e->playing || e->tg.left || e->tg.v > 0.0f;
	int s0 = 0;

	/* snap: pending actions fire on their grid point, sample-exact, in press order */
	while (run && e->playing) {
		int bi = -1;

		for (int i = 0; i < e->npend; i++) {
			if (e->pend[i].at < e->M + ENG_BLOCK && (bi < 0 || e->pend[i].at < e->pend[bi].at)) {
				bi = i;
			}
		}
		if (bi < 0) {
			break;
		}
		struct eng_pend p = e->pend[bi];
		int off = (int)(p.at - e->M); /* e->M = this block's first frame */

		off = off < s0 ? s0 : off;
		memmove(&e->pend[bi], &e->pend[bi + 1], sizeof(p) * (size_t)(e->npend - bi - 1));
		e->npend--;
		render_seg(e, s0, off, g, L, R, true);
		s0 = off;
		act(e, p.act, p.arg, p.anchor, off);
	}
	render_seg(e, s0, ENG_BLOCK, g, L, R, run);
	if (e->playing) {
		e->M += ENG_BLOCK;
	}
	for (int i = 0; i < ENG_BLOCK; i++) {
		float l = L[i] * mg[i] * (1.0f / 32768.0f), r = R[i] * mg[i] * (1.0f / 32768.0f);

		soft_limit(&l);
		soft_limit(&r);
		l *= 32767.0f;
		r *= 32767.0f;
		out[2 * i] = (int16_t)(l < 0.0f ? l - 0.5f : l + 0.5f);
		out[2 * i + 1] = (int16_t)(r < 0.0f ? r - 0.5f : r + 0.5f);
	}
	/* song end (no loop): stop and rewind */
	if (e->playing && e->have_song && e->S >= (int64_t)e->song.frames) {
		transport(e, false);
		e->S = 0;
		e->sfrac = 0;
		loop_off(e);
		reprime_aligned(e);
	}
	if (e->blk % 4 == 0 || e->rd.done) { /* every 8 ms, and right after a read */
		e->rd.done = false;
		schedule(e);
	}
	leds(e);
	e->blk++;
	e->T += ENG_BLOCK;
}

/* ---- setup ---- */

void eng_cfg_default(struct eng_cfg *c)
{
	*c = (struct eng_cfg){.pair_blocks = ENG_MS(50), .snap_on = true, .snap_grid = ENG_G16,
			      .late_ms = 30, .pickup_hint = true, .speed_q16 = 65536u,
			      .capacity = 1300};
}

void eng_init(struct eng *e, const struct eng_cfg *c, const struct eng_port *p)
{
	memset(e, 0, sizeof(*e));
	e->cfg = *c;
	e->port = *p;
	e->capacity = c->capacity;
	e->inc_q = (uint64_t)c->speed_q16 << 16;
	e->mvol = 12;
	e->master.v = e->master.tgt = 12.0f / MVOL_STEPS;
	e->song.beats_per_bar = 4;
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->fpos[n] = 0xFFFFu;
		e->slot[n].mute.v = e->slot[n].mute.tgt = 1.0f;
		e->voice[n].dir = 1;
		e->voice[n].dec_id = -1;
		for (int i = 0; i < ENG_CACHE; i++) {
			e->voice[n].tag[i] = -1;
		}
	}
}

void eng_load(struct eng *e, const struct eng_song *s)
{
	e->song = *s;
	e->have_song = true;
	e->beat_q = beat_q(e);
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_voice *v = &e->voice[n];

		v->lba = s->stem[n].lba;
		v->blocks = s->stem[n].blocks;
		v->trim = s->stem[n].gain;
		v->uf = 1.0f;
		if (v->blocks) {
			(void)reprime(e, v, 0, 0); /* underrun until the first blocks arrive */
		}
	}
}
