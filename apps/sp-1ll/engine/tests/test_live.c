/*
 * sp-1ll live input (engine/live.h) on the host: a simulated USB host sends 48-frame packets
 * every millisecond of its own clock (drifting against the device's), stamped with a device
 * counter; the device claims and renders 96-frame blocks every 2 ms with timing jitter.
 *
 *   exact     packets stamped at the claims, no drift: the output is the greedy ADPCM stream
 *             decoded, LIVE_TARGET frames late, sample for sample (ring encode + partial decode)
 *   drift     +-100 / 250 ppm hosts with jitter: the ratio settles within 30 s, its 1 s means
 *             stay within +-5 ppm of their mean for the next 60 s, the fill inside 4 +- 1 ms,
 *             no underrun / resync, no click (sample step bound on a 1 kHz sine)
 *   stop      the host stops 100 ms and comes back: one stop, a fade (no step), it resumes
 *   overrun   the audio side stalls 20 ms: frames dropped and counted, then resynced
 *   determinism: the drift run's output hash, the same twice (run.sh compares -O1 and -O3)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "live.h"

static int fails;
#define CHECK(c)                                                                     \
	do {                                                                         \
		if (!(c)) {                                                          \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
			fails++;                                                     \
		}                                                                    \
	} while (0)

#define TPF   64.0                 /* counter ticks per device frame */
#define HZ    (48000.0 * TPF)
#define BLK   96
#define NRING 24

static uint8_t cache[NRING + LIVE_JB_BLKS][ADPCM_BLOCK];
static int16_t dec[ADPCM_FRAMES * 2];
static struct live lv;

static uint32_t rng = 1;
static double urand(void) /* 0..1, deterministic */
{
	rng = rng * 1664525u + 1013904223u;
	return (double)(rng >> 8) / 16777216.0;
}

struct run {
	double ppm, jit_ticks;   /* host clock offset, claim jitter (ticks, +-) */
	double secs;
	double stop_at, stop_len; /* host stops (s), 0 = never */
	double stall_at;          /* the device skips 10 claims at this time (s), 0 = never */
	/* results */
	double emean, edev, fill_lo, fill_hi, maxstep;
	uint32_t hash, under, stops, resyncs, over;
	double settle;           /* s: last time a 1 s mean was over 5 ppm off the final mean */
};

static uint32_t mix(uint32_t h, int16_t s)
{
	return (h ^ (uint16_t)s) * 16777619u;
}

static void simulate(struct run *r, bool exact)
{
	static float L[BLK], R[BLK], g[BLK];
	static double emeans[400];
	double hz = 1000.0 * (1.0 + r->ppm * 1e-6), tpkt = HZ / hz; /* ticks per host packet */
	double next_pkt = 0.0;
	long pkt = 0;
	int nblk = (int)(r->secs * 500.0), nsec = 0;
	double esum = 0.0;
	int16_t pcm[2 * 48];
	float prev = 0.0f;

	memset(&lv, 0, sizeof(lv));
	atomic_store(&lv.in.gain, 65536u);
	live_start(&lv, cache, NRING + LIVE_JB_BLKS, dec, (float)HZ);
	for (int i = 0; i < BLK; i++) {
		g[i] = 1.0f;
	}
	r->fill_lo = 1e9;
	r->fill_hi = -1e9;
	r->maxstep = 0.0;
	r->hash = 2166136261u;
	for (int b = 0; b < nblk; b++) {
		double claim = 1000.0 + b * 2.0 * 48.0 * TPF + (exact ? 0.0 : (urand() * 2.0 - 1.0) * r->jit_ticks);
		double sec = claim / HZ;

		while (next_pkt <= claim) { /* the host's packets up to the claim */
			double hs = (double)pkt / hz; /* host seconds */
			bool stopped = r->stop_len > 0.0 && hs >= r->stop_at && hs < r->stop_at + r->stop_len;

			if (!stopped) {
				for (int i = 0; i < 48; i++) {
					double ht = hs + i / (48000.0 * (1.0 + r->ppm * 1e-6));
					int16_t s = (int16_t)lrint(12000.0 * sin(2.0 * M_PI * 1000.0 * ht));

					pcm[2 * i] = s;
					pcm[2 * i + 1] = (int16_t)(-s / 2);
				}
				live_put(&lv.in, pcm, 48, (uint32_t)(exact ? claim : next_pkt));
			}
			pkt++;
			next_pkt = exact ? (double)(pkt / 2) * 2.0 * 48.0 * TPF : pkt * tpkt;
		}
		if (r->stall_at > 0.0 && sec >= r->stall_at && sec < r->stall_at + 0.02) {
			continue; /* the audio thread stalls: no claim */
		}
		live_claim(&lv, (uint32_t)(uint64_t)claim);
		if (!exact && lv.st == LIVE_RUN && sec > 30.0) {
			/* the fill at the claim: frames in (the last packet's run on to the claim) less
			 * frames played
			 */
			double x = ((uint32_t)(uint64_t)claim - atomic_load(&lv.in.t)) / TPF;
			double fill = (double)(lv.E - lv.P) + (x < 48.0 ? x : 48.0);

			r->fill_lo = fill < r->fill_lo ? fill : r->fill_lo;
			r->fill_hi = fill > r->fill_hi ? fill : r->fill_hi;
		}
		memset(L, 0, sizeof(L));
		memset(R, 0, sizeof(R));
		live_render(&lv, g, L, R, BLK);
		for (int i = 0; i < BLK; i++) {
			int16_t s = (int16_t)lrintf(L[i]);

			r->hash = mix(mix(r->hash, s), (int16_t)lrintf(R[i]));
			if (b > 50) {
				double d = fabs((double)L[i] - prev);

				r->maxstep = d > r->maxstep ? d : r->maxstep;
			}
			prev = L[i];
		}
		if (exact) {
			continue;
		}
		esum += lv.e;
		if ((b + 1) % 500 == 0 && nsec < 400) {
			emeans[nsec++] = esum / 500.0 * 1e6;
			esum = 0.0;
		}
	}
	r->under = lv.under;
	r->stops = lv.stops;
	r->resyncs = lv.resyncs;
	r->over = atomic_load(&lv.in.over);
	if (exact || nsec < 40) {
		return;
	}
	double m = 0.0, dev = 0.0;

	for (int i = 30; i < nsec; i++) {
		m += emeans[i];
	}
	m /= nsec - 30;
	r->settle = 0.0;
	for (int i = 0; i < nsec; i++) {
		double d = fabs(emeans[i] - m);

		if (i >= 30) {
			dev = d > dev ? d : dev;
		}
		if (d > 5.0) {
			r->settle = i + 1;
		}
	}
	r->emean = m;
	r->edev = dev;
}

/* Packets stamped at the claims, no drift: the fill sits on the target, the ratio stays 1, so
 * every output frame is a decoded frame: the greedy encoder's stream, LIVE_TARGET late.
 */
static void test_exact(void)
{
	enum { N = 48000 };
	static int16_t in[2 * N], ref[2 * N];
	static uint8_t blk[ADPCM_BLOCK];
	static float L[BLK], R[BLK], g[BLK];
	struct adpcm_enc enc = {0};
	int16_t d[ADPCM_FRAMES * 2];
	int pos = 0, bad = 0, first = -1;

	for (int i = 0; i < N; i++) {
		int16_t s = (int16_t)lrint(9000.0 * sin(i * 0.031) + 3000.0 * sin(i * 0.47));

		in[2 * i] = s;
		in[2 * i + 1] = (int16_t)(s / 3 - 2000);
	}
	for (int i = 0; i < N;) { /* the reference: one greedy stream, whole blocks decoded */
		int n = adpcm_enc_run(&enc, blk, in + 2 * i, N - i);

		i += n;
		if (enc.k == 0) {
			adpcm_decode(blk, d);
			memcpy(ref + 2 * pos, d, sizeof(d));
			pos += ADPCM_FRAMES;
		}
	}
	memset(&lv, 0, sizeof(lv));
	atomic_store(&lv.in.gain, 65536u);
	live_start(&lv, cache, NRING + LIVE_JB_BLKS, dec, (float)HZ);
	for (int i = 0; i < BLK; i++) {
		g[i] = 1.0f;
	}
	int sent = 0, out = 0;

	for (int b = 0; b < N / BLK - 4; b++) {
		uint32_t now = (uint32_t)(b * 1000u);

		live_put(&lv.in, in + 2 * sent, 48, now);
		live_put(&lv.in, in + 2 * (sent + 48), 48, now);
		sent += 96;
		live_claim(&lv, now);
		bool full = lv.st == LIVE_RUN && lv.uf >= 1.0f; /* not the fade in */

		memset(L, 0, sizeof(L));
		memset(R, 0, sizeof(R));
		live_render(&lv, g, L, R, BLK);
		for (int i = 0; i < BLK; i++, out++) {
			if (!full) {
				continue;
			}
			if (first < 0) {
				first = out;
			}
			/* the claim counts the block's own frames in: the delay is the target less
			 * one block
			 */
			int k = out - (LIVE_TARGET - BLK);
			if (k >= 0 && k < pos && ((int16_t)L[i] != ref[2 * k] ||
						  (int16_t)R[i] != ref[2 * k + 1])) {
				bad++;
			}
		}
	}
	printf("live exact: %d frames from %d, %d differ, e %.1f ppm\n", out - first, first, bad,
	       lv.e * 1e6);
	CHECK(first >= 0 && first < 600);
	CHECK(bad == 0);
	CHECK(lv.e == 0.0f && lv.under == 0 && lv.resyncs == 0);
}

/* Packets before a take (no live voice) are dropped as idle, not counted as overflow: U1's usb
 * line showed over climbing 48 frames a packet while nothing was taken.
 */
static void test_idle(void)
{
	static int16_t pcm[2 * 48];

	memset(&lv, 0, sizeof(lv));
	for (int i = 0; i < 10; i++) {
		live_put(&lv.in, pcm, 48, 0);
	}
	CHECK(atomic_load(&lv.in.idle) == 480 && atomic_load(&lv.in.over) == 0);
	live_start(&lv, cache, NRING + LIVE_JB_BLKS, dec, (float)HZ);
	live_put(&lv.in, pcm, 48, 0);
	CHECK(atomic_load(&lv.in.idle) == 480 && atomic_load(&lv.in.over) == 0 &&
	      atomic_load(&lv.in.wr) == 48);
}

int main(void)
{
	test_idle();
	test_exact();

	const double ppms[] = {100.0, -100.0, 250.0, -250.0};

	for (unsigned i = 0; i < sizeof(ppms) / sizeof(ppms[0]); i++) {
		struct run r = {.ppm = ppms[i], .jit_ticks = 307.0 /* +-100 us */, .secs = 90.0};

		simulate(&r, false);
		printf("live drift %+.0f ppm: e mean %+.1f ppm, 1 s means +-%.2f ppm after 30 s, "
		       "settled %.0f s, fill %.0f..%.0f, under %u stops %u resyncs %u over %u, step %.0f\n",
		       r.ppm, r.emean, r.edev, r.settle, r.fill_lo, r.fill_hi, r.under, r.stops,
		       r.resyncs, r.over, r.maxstep);
		CHECK(fabs(r.emean - r.ppm) < 10.0);
		CHECK(r.edev <= 5.0);
		CHECK(r.settle <= 30.0);
		CHECK(r.fill_lo >= LIVE_TARGET - 48 && r.fill_hi <= LIVE_TARGET + 48);
		CHECK(r.under == 0 && r.stops == 0 && r.resyncs == 0 && r.over == 0);
		CHECK(r.maxstep < 12000.0 * 2.0 * M_PI * 1000.0 / 48000.0 * 1.3);
	}
	{
		struct run r = {.ppm = 50.0, .jit_ticks = 307.0, .secs = 20.0, .stop_at = 8.0,
				.stop_len = 0.1};

		simulate(&r, false);
		printf("live stop: stops %u under %u resyncs %u, step %.0f, state %u\n", r.stops,
		       r.under, r.resyncs, r.maxstep, lv.st);
		CHECK(r.stops + r.under == 1 && r.resyncs == 0); /* the reader runs dry first */
		CHECK(r.maxstep < 12000.0 * 2.0 * M_PI * 1000.0 / 48000.0 * 1.3);
		CHECK(lv.st == LIVE_RUN && lv.uf == 1.0f);
	}
	{
		struct run r = {.ppm = -50.0, .jit_ticks = 307.0, .secs = 20.0, .stall_at = 8.0};

		simulate(&r, false);
		printf("live stall: over %u, resyncs %u, under %u, state %u\n", r.over, r.resyncs,
		       r.under, lv.st);
		CHECK(r.over > 0 && r.resyncs + r.under >= 1);
		CHECK(lv.st == LIVE_RUN && lv.uf == 1.0f);
	}
	struct run a = {.ppm = 120.0, .jit_ticks = 307.0, .secs = 10.0};
	struct run b = a;

	rng = 7;
	simulate(&a, false);
	rng = 7;
	simulate(&b, false);
	CHECK(a.hash == b.hash);
	printf("live determinism: %08x\n", a.hash);
	printf("%s\n", fails ? "live: FAIL" : "live: ok");
	return fails != 0;
}
