/*
 * Host test for the sp-1ll engine core (engine.c): three 4-stem songs made here with the
 * ADPCM encoder, a port that answers reads after a set number of audio blocks, and checks for
 * mixing, ADPCM streaming, the layer-switch glide landing on 1/16, snap timing and the late
 * window, cut latency in blocks, the vol pair window, stop / exit gate, admission, the beat
 * clock (tempo ratio, lead change glide), switches landing on the bar sample-exact, take all
 * in roll order, the roll pausing and resuming, mix-in entry pickup by crossing, swap park /
 * resume, 8 voices crossfading, brake and backspin, random fader traces,
 * bit-identical determinism; effects: the macro bottom zone bit-identical to dry, the role
 * default macros, the macro layer glide, admission (fits / refused + nack, dearer filter
 * modes), the CPU guard, the tape stop curve, beat repeat / stutter, role sweeps on sines;
 * chains: the record (shared vector), node order, no click on engage / bypass / order change,
 * loads in order (refusals nacked and logged, no instance moved), the chain table's rows,
 * chance rolls from the seed, a pinned determinism hash.
 * Run: apps/sp-1ll/engine/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "engine.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

#define SECS   30
#define FRAMES (SECS * ENG_RATE)
#define SBLK   ((FRAMES + ENG_FPB - 1) / ENG_FPB)
#define SLEN   (2 + 6 * SBLK) /* blocks per song (4 stems; a baked song's tracks after them) */
#define NSONG  3
#define LBA0   20000 /* the first song's first block on the "card" */
#define LBA(i) (LBA0 + (i) * SLEN)

#define SETB   (LBA0 + NSONG * SLEN) /* a set record's blocks after the songs */
#define JAMB   (SETB + ENG_SET_BLOCKS) /* a jam's blocks 0 (header) and 1 (start state) */
static uint8_t img[(NSONG * SLEN + ENG_SET_BLOCKS + 2) * 512];
static int16_t ref[NSONG][4][SBLK * ENG_FPB * 2]; /* decoded stems */
static struct eng_item items[NSONG];
static bool sine_mode; /* make_song: stem n a sine at 220 x (n + 1) Hz (the effect sweeps) */
static bool kick_mode; /* make_song: stem 0 a 60 Hz kick (100 ms) on every beat, else silent */
static bool lofi_half; /* setup(): a lo-fi mix runs at 24 kHz (the exact 48 kHz tests: off) */
static int lofi_sh;    /* make_song: lo-fi, 48 kHz >> sh stored (stem n's stored frame k = frame k << sh) */
static uint8_t lofi_hiss; /* make_song: header byte 504 */
static int8_t stem_sh[4] = {-1, -1, -1, -1}; /* make_song: stem n's own lo-fi (version 2), -1 = lofi_sh */

static void le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* Song i, stem n: a distinct saw per channel, plus noise; then encode and keep the decode.
 * Songs 0 and 1 at 120 BPM, song 2 at 100; song 1 rolls vocals, other, bass, drums.
 */
static void make_song(int i, uint32_t bpm, uint8_t roll)
{
	static int16_t pcm[ENG_FPB * 2];
	uint32_t x = 2463534242u + (uint32_t)i;
	uint8_t *h = img + (size_t)i * SLEN * 512;

	memcpy(h, "SP1LSNG1", 8);
	h[8] = 1;
	le32(h + 12, ENG_RATE >> lofi_sh);
	h[198] = 0;
	if (stem_sh[0] >= 0) { /* version 2: the stems' rates in byte 198, the header's the fastest */
		int lo = 2;

		h[8] = 2;
		for (int n = 0; n < 4; n++) {
			h[198] |= (uint8_t)(stem_sh[n] << 2 * n);
			lo = stem_sh[n] < lo ? stem_sh[n] : lo;
		}
		le32(h + 12, ENG_RATE >> lo);
	}
	le32(h + 16, FRAMES);
	h[504] = lofi_hiss;
	le32(h + 20, bpm << 16);
	le32(h + 24, 0);
	h[28] = 4;
	h[31] = 0x01; /* grid */
	h[196] = roll;
	for (int n = 0; n < 4; n++) {
		uint8_t idx[2] = {0, 0};
		int sh = stem_sh[n] >= 0 ? stem_sh[n] : lofi_sh;

		le32(h + 48 + 16 * n, 1 + (uint32_t)n * SBLK);
		le32(h + 52 + 16 * n, (SBLK + (1 << sh) - 1) >> sh);
		h[56 + 16 * n] = (uint8_t)n;
		for (int b = 0; b < (SBLK + (1 << sh) - 1) >> sh; b++) {
			for (int f = 0; f < ENG_FPB; f++) {
				int t = (b * ENG_FPB + f) << sh;

				x ^= x << 13;
				x ^= x >> 17;
				x ^= x << 5;
				int kt = t % (int)(ENG_RATE * 60 / bpm);
				int s = t >= FRAMES ? 0
					: kick_mode && n == 0 ? (kt < 4800 ? (int)(12000.0 * (1.0 - kt / 4800.0) *
						sin(6.283185307179586 * 60.0 * kt / ENG_RATE)) : 0)
					: sine_mode ? (int)(8000.0 * sin(6.283185307179586 * 220.0 * (n + 1) * t / ENG_RATE))
						    : ((t * (40 + 17 * n + 7 * i)) % 4000 - 2000) * 4 + (int)(x >> 24) - 128;

				pcm[2 * f] = (int16_t)s;
				pcm[2 * f + 1] = (int16_t)(-s / 2);
			}
			uint8_t *blk = h + 512 * (1 + n * SBLK + b);

			adpcm_encode(pcm, blk, idx);
			adpcm_decode(blk, &ref[i][n][b * ENG_FPB * 2]);
		}
	}
	le32(h + 508, eng_crc32(h, 508));
	items[i] = (struct eng_item){.lba = LBA(i), .blocks = SLEN};
}

/* The three songs. Encoding them is most of a test's time, and the tests ask for the same few
 * kinds over and over: a kind made before is copied back.
 */
static void make_songs(void)
{
	static struct {
		int key[8];
		uint8_t *img;
		int16_t *ref;
		struct eng_item items[NSONG];
	} memo[8], *m;
	const int key[8] = {lofi_sh, lofi_hiss, kick_mode, sine_mode, stem_sh[0], stem_sh[1], stem_sh[2], stem_sh[3]};
	const size_t len = (size_t)NSONG * SLEN * 512;

	for (m = memo; m < memo + 8 && m->img; m++) {
		if (!memcmp(m->key, key, sizeof(key))) {
			memcpy(img, m->img, len);
			memcpy(ref, m->ref, sizeof(ref));
			memcpy(items, m->items, sizeof(items));
			return;
		}
	}
	make_song(0, 120, 0);
	make_song(1, 120, 0x1B);
	make_song(2, 100, 0);
	if (m < memo + 8) {
		memcpy(m->key, key, sizeof(key));
		m->img = malloc(len);
		m->ref = malloc(sizeof(ref));
		memcpy(m->img, img, len);
		memcpy(m->ref, ref, sizeof(ref));
		memcpy(m->items, items, sizeof(items));
	}
}

/* The port: one read in flight, answered `lat` blocks later (0 = before the next block). */
struct tport {
	struct eng *e;
	int lat, due;
	uint32_t lba, n;
	uint8_t *dst;
	bool busy, playing;
	int play_calls, offs, bad;
	uint32_t lo, hi, hits; /* reads that touch blocks lo .. hi - 1 */
};

static void p_read(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst)
{
	struct tport *p = ctx;

	p->hits += lba < p->hi && lba + n > p->lo;
	p->bad += p->busy || n == 0 || n > ENG_READ_MAX || lba < LBA0 ||
		  lba + n > JAMB + 2;
	p->busy = true;
	p->lba = lba;
	p->n = n;
	p->dst = dst;
	p->due = p->lat;
}

static void p_playing(void *ctx, bool on)
{
	struct tport *p = ctx;

	p->playing = on;
	p->play_calls++;
}

static void p_off(void *ctx)
{
	((struct tport *)ctx)->offs++;
}

static struct eng E;
static struct tport P;
static int16_t out[ENG_BLOCK * 2];

/* Song speed steps that landed by the net (a stem not read ahead after 4 beats), over every test:
 * none but the net's own test's (forced_meant).
 */
static uint32_t forced_all, forced_meant;

static void setup_cfg(int lat, const struct eng_cfg *c)
{
	struct eng_song s;

	forced_all += E.spd_forced;
	memset(&P, 0, sizeof(P));
	P.e = &E;
	P.lat = lat;
	eng_init(&E, c, &(struct eng_port){.ctx = &P, .read = p_read, .playing = p_playing,
					   .poweroff = p_off});
	CHECK(eng_song_parse(img, LBA0, items[0].blocks, &s) == 0);
	eng_load(&E, &s);
	eng_set_list(&E, items, NSONG, 0);
}

/* The scripted tests run a flat CPU model, 90 a voice in any state (1,060 - 90 per voice for
 * the effects, reads free, a 1,300 blk/s card), so their effect admissions and hashes do not move with the measured table;
 * the CPU cap's own tests (setup_cap) run the defaults.
 */
static void setup(int lat, uint32_t speed_q16)
{
	struct eng_cfg c;

	eng_cfg_default(&c);
	c.speed_q16 = speed_q16;
	c.cost[ENG_CY_OVERHEAD] = ENG_CPU_FRAME * c.budget_pct / 100 - 1060;
	c.cost[ENG_CY_VOICE] = c.cost[ENG_CY_RESAMPLE] = c.cost[ENG_CY_XFADE] = 90;
	c.cost[ENG_CY_CUT] = 90;
	c.rd_req_us = c.rd_blk_us = 0;
	c.capacity = 1300; /* 8 voices at 1.0x fit the read rate */
	c.half = lofi_half;
	c.fn_brake = true;
	setup_cfg(lat, &c);
}

static void setup_cap(int lat)
{
	struct eng_cfg c;

	eng_cfg_default(&c);
	setup_cfg(lat, &c);
}

static void step(void)
{
	if (P.busy && P.due-- <= 0) {
		memcpy(P.dst, img + 512 * (size_t)(P.lba - LBA0), 512 * P.n);
		P.busy = false;
		eng_post_io(&E, (struct eng_ev){.type = ENG_EV_READ, .v = 1});
	}
	eng_render(&E, out);
}

static void run(int blocks)
{
	while (blocks--) {
		step();
	}
}

static void key(int k, bool dn)
{
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_KEY, .a = (uint8_t)k, .v = dn});
}

static void fader(int n, int v)
{
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_FADER, .a = (uint8_t)n, .v = (uint16_t)v});
}

/* No fader moved under the keys just released (the rail freeze): the scan sends no read
 * after it, and its window lapses (here at once: the next read is a move).
 */
static void no_thaw(void)
{
	step();
	E.thawn = 0;
}

static void faders(int a, int b, int c, int d)
{
	fader(0, a);
	fader(1, b);
	fader(2, c);
	fader(3, d);
}

static int16_t expect(float sum)
{
	float l = sum * 0.5625f * (1.0f / 32768.0f); /* master 12/16, squared */

	l *= 32767.0f;
	return (int16_t)(l < 0.0f ? l - 0.5f : l + 0.5f);
}

static void test_parse(void)
{
	struct eng_song s;
	static uint8_t bad[512];

	CHECK(eng_song_parse(img, LBA0, items[0].blocks, &s) == 0);
	CHECK(s.frames == FRAMES && s.bpm == 120u << 16 && s.stem[3].lba == LBA0 + 1 + 3 * SBLK);
	CHECK(s.stem[0].gain == 1.0f);
	memcpy(bad, img, 512);
	bad[100] ^= 1;
	CHECK(eng_song_parse(bad, LBA0, SLEN, &s) != 0); /* crc */
	CHECK(eng_song_parse(img, LBA0, 4 * SBLK, &s) != 0);     /* stems past the extent */
}

/* Slot 0 alone, then all four: every frame equals the decoded stems' sum at 1.0x. */
static void test_mix_stream(void)
{
	int bad0 = 0, bad4 = 0;

	setup(3, 65536);
	faders(1023, 0, 0, 0);
	run(100); /* reads fill the rings while stopped */
	CHECK(E.voice[0].uf == 1.0f);
	key(ENG_PLAY, true);
	step(); /* start: transport fades in over this block */
	key(ENG_PLAY, false);
	CHECK(P.playing && P.play_calls == 1);
	for (int b = 1; b < 1500; b++) { /* 3 s */
		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			int f = b * ENG_BLOCK + i;

			bad0 += out[2 * i] != expect((float)ref[0][0][2 * f]) ||
				out[2 * i + 1] != expect((float)ref[0][0][2 * f + 1]);
		}
	}
	CHECK(bad0 == 0);
	faders(1023, 1023, 1023, 1023);
	step();
	for (int b = 1501; b < 3000; b++) {
		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			int f = b * ENG_BLOCK + i;
			float l = 0.0f, r = 0.0f;

			for (int n = 0; n < 4; n++) {
				l += (float)ref[0][n][2 * f];
				r += (float)ref[0][n][2 * f + 1];
			}
			float lm = l * 0.5625f * (1.0f / 32768.0f);

			if (lm > 0.8f || lm < -0.8f) {
				continue; /* limiter: covered by the clip check */
			}
			bad4 += out[2 * i] != expect(l) || out[2 * i + 1] != expect(r);
		}
	}
	CHECK(bad4 == 0);
	CHECK(E.underruns == 0 && E.read_errors == 0 && P.bad == 0);
	printf("  stream: %u reads for 4 voices x 6 s (%u blocks)\n", E.reads, 4 * 6 * 95);
}

/* A slow card: each read 40 ms late. The voices underrun, fade, and pick up in sync. */
static void test_underrun(void)
{
	setup(20, 65536);
	faders(1023, 1023, 1023, 1023);
	run(800); /* the rings fill while stopped */
	key(ENG_PLAY, true);
	run(2000);
	CHECK(E.underruns > 0);
	CHECK(E.voice[0].ipos == E.tl[0].S && E.voice[3].ipos == E.tl[0].S); /* in sync */
	CHECK(P.bad == 0);
}

/* A layer switch (Function held) then a fader move: lands on a 1/16 point >= 30 ms later. */
static void test_glide(void)
{
	setup(1, 65536);
	faders(512, 512, 512, 512);
	run(50);
	key(ENG_PLAY, true);
	run(300);
	key(ENG_PLAY, false);
	key(ENG_FN, true);
	run(5);
	key(ENG_FN, false);
	run(3);
	CHECK(E.slot[1].wait);
	fader(1, 513); /* inside the deadband: holds */
	run(1);
	CHECK(E.slot[1].wait && E.slot[1].vol.v == E.slot[1].vol.tgt);
	for (int k = 0; k < 6; k++) {
		run(k * 7 + 1);
		fader(1, 900);
		uint64_t t0 = E.T;
		int64_t m0 = E.M;

		step();
		int64_t m1 = m0 + (int64_t)(E.slot[1].glide_end - t0);
		int64_t st = 6000; /* 1/16 at 120 BPM = 125 ms */

		CHECK(m1 - m0 >= 1440);
		CHECK(m1 - m0 < 1440 + st);
		CHECK(m1 % st == 0); /* downbeat 0, started at 0: grid at multiples */
		CHECK(E.slot[1].vol.tgt == 900.0f / 1023.0f);
		/* lands exactly on the grid point */
		while (E.T + ENG_BLOCK <= E.slot[1].glide_end) {
			step();
		}
		int rest = (int)(E.slot[1].glide_end - E.T);

		CHECK(E.slot[1].vol.left == (uint32_t)rest);
		step();
		CHECK(E.slot[1].vol.v == 900.0f / 1023.0f && E.slot[1].vol.left == 0);
		/* back to waiting for the next run */
		key(ENG_FN, true);
		run(2);
		key(ENG_FN, false);
		fader(1, 512);
		run(1);
		key(ENG_FN, true);
		run(2);
		key(ENG_FN, false);
		run(1);
	}
	/* stopped: 100 ms flat */
	key(ENG_FN, true);
	key(ENG_PLAY, true);
	run(510);
	key(ENG_PLAY, false);
	key(ENG_FN, false);
	run(1);
	E.thawn = 0;
	CHECK(!E.playing);
	fader(2, 100);
	uint64_t t0 = E.T;

	step();
	CHECK(E.slot[2].glide_end - t0 == 4800);
}

/* Snap: a loop press 28 ms after a 1/16 point acts at once (late window), 32 ms after waits
 * for the next point and fires there sample-exact.
 */
static void test_snap(void)
{
	for (int late = 14; late <= 16; late += 2) { /* blocks: 28 ms, 32 ms */
		setup(1, 65536);
		faders(1023, 0, 0, 0);
		run(50);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		run(3000 - 1); /* M = 6 s = a 1/16 point */
		CHECK(E.M == 288000);
		run(late);
		key(ENG_PLAY, true); /* loop, default 1 beat */
		step();
		if (late == 14) {
			CHECK(E.loop_on && E.npend == 0);
			CHECK(E.tl[0].la == 288000 && E.tl[0].lz == 288000 + 24000);
		} else {
			CHECK(!E.loop_on && E.npend == 1);
			while (!E.loop_on && E.M < 300000) {
				step();
			}
			CHECK(E.loop_on && E.tl[0].la == 294000 && E.tl[0].lz == 318000);
		}
		key(ENG_PLAY, false); /* tap: latches */
		run(2);
		CHECK(E.loop_on && E.loop_latch);
		run(30 * 500 / 2); /* 30 loop passes */
		CHECK(E.tl[0].S >= E.tl[0].la && E.tl[0].S < E.tl[0].lz);
		CHECK(E.voice[0].ipos == E.tl[0].S);
		key(ENG_PLAY, true); /* latched: releases */
		step();
		key(ENG_PLAY, false);
		CHECK(!E.loop_on);
		CHECK(E.underruns == 0);
	}
	/* length: Play + vol+ doubles, snapped from the press; 16 pending, the 17th acts */
	setup(1, 65536);
	run(50);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(1000);
	key(ENG_PLAY, true);
	run(200);
	CHECK(E.loop_on && !E.loop_latch);
	key(ENG_VUP, true); /* Play held + a vol key: nothing (the length is the rocker's tap) */
	run(30);
	key(ENG_VUP, false);
	run(100);
	CHECK(E.loop_e == 0 && E.tl[0].lz - E.tl[0].la == 24000);
	key(ENG_PLAY, false); /* hold: momentary */
	step();
	CHECK(!E.loop_on);
}

/* Snap strength and swing. A loop pressed `d` frames after the 1/16 point at 288,000 (the next
 * one: 294,000) with the settings given; returns where the loop starts (la).
 */
static int64_t snap_press(int strength, int late_ms, int swing, int d)
{
	struct eng_cfg c;

	eng_cfg_default(&c);
	c.cost[ENG_CY_OVERHEAD] = ENG_CPU_FRAME * c.budget_pct / 100 - 1060; /* setup()'s model */
	c.cost[ENG_CY_VOICE] = c.cost[ENG_CY_RESAMPLE] = c.cost[ENG_CY_XFADE] = c.cost[ENG_CY_CUT] = 90;
	if (strength >= 0) { /* -1: the defaults, untouched */
		c.snap_on = (uint8_t)strength;
		c.late_ms = (uint8_t)late_ms;
		c.swing = (uint8_t)swing;
	}
	setup_cfg(1, &c);
	faders(1023, 0, 0, 0);
	run(50);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(3000 - 1);
	CHECK(E.M == 288000);
	run(d / ENG_BLOCK);
	key(ENG_PLAY, true);
	step();
	bool now = E.loop_on;

	while (!E.loop_on && E.M < 310000) {
		step();
	}
	CHECK(E.loop_on && E.underruns == 0);
	CHECK(now == (E.npend == 0 && E.tl[0].la <= 288000 + d));
	return E.tl[0].la;
}

static void test_snap_dial(void)
{
	/* full (the default): late 28 ms at once from the point, 32 ms and 25 ms early wait */
	CHECK(snap_press(-1, 0, 0, 1344) == 288000);
	CHECK(snap_press(-1, 0, 0, 1536) == 294000);
	CHECK(snap_press(-1, 0, 0, 4800) == 294000);
	CHECK(snap_press(ENG_SNAP_FULL, 30, 0, 4800) == 294000);
	/* loose: 25 ms before the point stays at the press; 50 ms before (and 32 ms after) waits;
	 * a 20 ms window: 25 ms early waits
	 */
	CHECK(snap_press(ENG_SNAP_LOOSE, 30, 0, 4800) == 292800);
	CHECK(snap_press(ENG_SNAP_LOOSE, 30, 0, 3552) == 294000);
	CHECK(snap_press(ENG_SNAP_LOOSE, 30, 0, 1536) == 294000);
	CHECK(snap_press(ENG_SNAP_LOOSE, 30, 0, 1344) == 288000);
	CHECK(snap_press(ENG_SNAP_LOOSE, 20, 0, 4800) == 294000);
	/* off: every press where the hand put it */
	CHECK(snap_press(ENG_SNAP_OFF, 30, 0, 1344) == 288000 + 1344);
	CHECK(snap_press(ENG_SNAP_OFF, 30, 0, 3552) == 288000 + 3552);
	CHECK(snap_press(ENG_SNAP_OFF, 30, 0, 4800) == 292800);
	/* swing 4/12: the off 1/16 at 294,000 moves to 296,000 (its late window with it), the
	 * beat's own points stay
	 */
	CHECK(snap_press(ENG_SNAP_FULL, 30, 4, 1344) == 288000);
	CHECK(snap_press(ENG_SNAP_FULL, 30, 4, 4800) == 296000);
	CHECK(snap_press(ENG_SNAP_FULL, 30, 4, 6240) == 296000);
	CHECK(snap_press(ENG_SNAP_FULL, 30, 4, 8064 + 960) == 296000);
	CHECK(snap_press(ENG_SNAP_FULL, 30, 4, 8064 + 1920) == 300000);
	CHECK(snap_press(ENG_SNAP_LOOSE, 30, 4, 6912) == 288000 + 6912);
	printf("  snap dial: full = late window only; loose = an early press within the window stays; off = the press; swing moves the off 1/16\n");
}

/* A Track tap cuts the slot within one block; 3 Tracks held solo the 4th. */
static void test_cut(void)
{
	setup(1, 65536);
	faders(0, 1023, 0, 0);
	run(50);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(100);
	CHECK(out[0] != 0 || out[2] != 0);
	key(ENG_T2, true);
	step(); /* the cut block ramps */
	step();
	int silent = 1;

	for (int i = 0; i < ENG_BLOCK * 2; i++) {
		silent &= out[i] == 0;
	}
	CHECK(silent);
	key(ENG_T2, false); /* tap: latched */
	run(10);
	CHECK(E.slot[1].cut && E.slot[1].mute.v == 0.0f);
	key(ENG_T2, true); /* tap again: back */
	run(2);
	key(ENG_T2, false);
	run(2);
	CHECK(!E.slot[1].cut && E.slot[1].mute.v == 1.0f);
	key(ENG_T1, true);
	key(ENG_T3, true);
	key(ENG_T4, true);
	run(2);
	CHECK(E.slot[1].mute.v == 1.0f && E.slot[0].mute.v == 0.0f && E.slot[3].mute.v == 0.0f);
	run(260); /* held past a tap: momentary cuts */
	key(ENG_T1, false);
	key(ENG_T3, false);
	key(ENG_T4, false);
	run(2);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].mute.v == 1.0f);
	}
}

/* Vol keys: a single press steps master volume after the pair window; the pair never does. */
static void test_vol(void)
{
	setup(1, 65536);
	run(10);
	key(ENG_VUP, true);
	run(ENG_MS(50)); /* acts at the block 50 ms after the press */
	CHECK(E.mvol == 12);
	run(1);
	CHECK(E.mvol == 13);
	key(ENG_VUP, false);
	run(2);
	key(ENG_VDN, true);
	run(10);
	key(ENG_VUP, true); /* inside 50 ms: the pair */
	run(2000);
	key(ENG_VUP, false);
	key(ENG_VDN, false);
	run(50);
	CHECK(E.mvol == 13);
	key(ENG_VDN, true); /* held: repeats from 500 ms, every 120 ms */
	run(ENG_MS(1000));
	key(ENG_VDN, false);
	CHECK(E.mvol == 13 - 1 - 5);
}

/* Function + Play 1 s stops (exit gate opens); Function alone 4 s powers off when stopped. */
static void test_stop_off(void)
{
	setup(1, 65536);
	run(10);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(100);
	key(ENG_FN, true);
	key(ENG_PLAY, true);
	run(ENG_MS(900));
	CHECK(E.playing);
	run(ENG_MS(110));
	CHECK(!E.playing && !P.playing && P.play_calls == 2);
	key(ENG_PLAY, false);
	key(ENG_FN, false);
	run(10);
	key(ENG_FN, true);
	run(ENG_MS(3990));
	CHECK(P.offs == 0);
	run(ENG_MS(20));
	CHECK(P.offs == 1);
	key(ENG_FN, false);
}

/* Half speed needs admission; a card measured too slow refuses it (nack, no change). */
static void test_admission(void)
{
	setup(1, 65536);
	run(10);
	eng_post_io(&E, (struct eng_ev){.type = ENG_EV_RATE, .v = 400});
	key(ENG_T1, true);
	key(ENG_RWD, true);
	run(30);
	key(ENG_RWD, false);
	run(5);
	key(ENG_T1, false);
	run(5);
	CHECK(E.nacks == 1 && !E.slot[0].half);
	eng_post_io(&E, (struct eng_ev){.type = ENG_EV_RATE, .v = 1300});
	key(ENG_T1, true);
	key(ENG_RWD, true);
	run(30);
	key(ENG_RWD, false);
	run(5);
	key(ENG_T1, false);
	run(5);
	CHECK(E.nacks == 1 && E.slot[0].half && !E.slot[0].cut);
}

/* Reverse via Track setup, then back: the voice rejoins the timeline. 2.0x streams clean. */
static void test_setup_speed(void)
{
	setup(1, 65536);
	faders(1023, 1023, 1023, 1023);
	run(50);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(1000);
	for (int k = 0; k < 2; k++) {
		key(ENG_T3, true);
		key(ENG_FWD, true);
		run(30);
		key(ENG_FWD, false);
		run(50); /* setup held 160 ms in all */
		key(ENG_T3, false);
		run(500);
	}
	CHECK(!E.slot[2].rev && E.voice[2].ipos == E.tl[0].S);
	CHECK(E.underruns == 0 && P.bad == 0);
	/* a setup hold leaves the cut as it found it: a cut slot takes its half speed and stays cut */
	key(ENG_T3, true);
	run(10);
	key(ENG_T3, false);
	run(50);
	CHECK(E.slot[2].cut);
	key(ENG_T3, true);
	key(ENG_RWD, true);
	run(30);
	key(ENG_RWD, false);
	run(50);
	key(ENG_T3, false);
	run(100);
	CHECK(E.slot[2].cut && E.slot[2].half && !E.slot[3].cut);

	setup(1, 131072);
	faders(1023, 1023, 1023, 1023);
	run(100);
	key(ENG_PLAY, true);
	run(2500);
	CHECK(E.underruns == 0 && P.bad == 0);
	CHECK(E.beat_q >> 32 == 12000); /* the beat clock follows the speed */
}

static uint32_t script(int lat)
{
	uint32_t hsh = 2166136261u;

	setup(lat, 65536);
	for (int b = 0; b < 6000; b++) {
		if (b == 20) {
			faders(800, 300, 1023, 10);
		}
		if (b == 60 || b == 61) {
			key(ENG_PLAY, b == 60);
		}
		if (b % 777 == 5) {
			key(ENG_PLAY, true);
		}
		if (b % 777 == 40) {
			key(ENG_PLAY, false);
		}
		if (b % 501 == 9) {
			key(ENG_T2, true);
		}
		if (b % 501 == 13) {
			key(ENG_T2, false);
		}
		if (b % 97 == 0) {
			fader(b % 4, (b * 37) % 1024);
		}
		step();
		for (int i = 0; i < ENG_BLOCK * 2; i++) {
			hsh = (hsh ^ (uint16_t)out[i]) * 16777619u;
		}
	}
	return hsh;
}

static void test_determinism(void)
{
	uint32_t a = script(2), b = script(2);

	CHECK(a == b);
	printf("  determinism: %08x\n", a);
}

/* ---- phase 3: songs, beat clock, transitions ---- */

static void tap(int k)
{
	key(k, true);
	step();
	key(k, false);
	step();
}

/* Function held: rwd down and held until the brake starts at the next block (a set with the
 * brake; a chord set's rocker is the chords', so the pads become hot cues).
 */
static void brk_press(void)
{
	E.cfg.fn_brake = true;
	E.cfg.pads = E.cfg.pads == ENG_PAD_CHORDS ? ENG_PAD_HCUE : E.cfg.pads;
	key(ENG_RWD, true);
	run(250);
}

static void play_from_start(void)
{
	faders(1023, 1023, 1023, 1023);
	run(300); /* the rings fill while stopped */
	key(ENG_PLAY, true);
	step(); /* M = 0 is this block's first frame */
	key(ENG_PLAY, false);
}

static void run_to(int64_t m)
{
	while (E.M < m) {
		step();
	}
}

/* A rocker tap, fwd (rwd): cue the next (previous) item; waits for its header. */
static void cue_next(int d)
{
	int k = d > 0 ? ENG_FWD : ENG_RWD;

	key(k, true);
	run(3);
	key(k, false);
	step();
	for (int i = 0; i < 500 && E.cue < 0; i++) {
		step();
	}
}

/* rocker + Play tap: take all. */
static void take_all(int rocker)
{
	key(rocker, true);
	step();
	tap(ENG_PLAY);
	key(rocker, false);
	step();
}

static int voices_used(void)
{
	int n = 0;

	for (int i = 0; i < ENG_VOICES; i++) {
		n += E.voice[i].tl >= 0;
	}
	return n;
}

/* Master tempo from the lead, a 100 BPM song at x 1.2, the lead change glide. */
static void test_beat_clock(void)
{
	setup(1, 65536);
	CHECK(E.bpm == 120u << 16 && E.beat_q >> 32 == 24000 && E.tl[0].inc_q == 1ull << 32);
	play_from_start();
	run(500);
	cue_next(1);
	cue_next(1);
	int j = E.cue;

	CHECK(j >= 0 && E.cue_idx == 2 && E.tl[j].song.bpm == 100u << 16);
	CHECK(E.tl[j].inc_q == 5153960755ull); /* 1.2 x 2^32 */
	take_all(ENG_FWD);
	CHECK(E.tl[j].run && E.tl[j].run_at % 96000 == 0 && E.tl[j].run_at > E.M);
	CHECK(E.tl[j].S == 0); /* its cue point, waiting for the bar */
	for (int b = 0; b < 6000 && E.lead != j; b++) {
		step();
	}
	CHECK(E.lead == j && E.bpm_steps == 8 && E.bpm == 120u << 16);
	/* one step per beat point, the grid re-anchored on it, 2 bars, then exactly 100 */
	uint32_t last = E.bpm;
	int steps = 0;

	for (int b = 0; b < 5000 && E.bpm_steps; b++) {
		step();
		if (E.bpm != last) {
			CHECK(E.bpm < last);
			CHECK((E.g0_q >> 32) >= E.M - ENG_BLOCK && (E.g0_q >> 32) < E.M);
			last = E.bpm;
			steps++;
		}
	}
	CHECK(steps == 8 && E.bpm == 100u << 16 && E.tl[j].inc_q == 1ull << 32);
	if (steps != 8 || E.bpm != 100u << 16) {
		printf("steps %d bpm %u left %d\n", steps, E.bpm, E.bpm_steps);
	}
	CHECK(E.beat_q >> 32 == 28800);
	CHECK(E.tl[0].inc_q == ((uint64_t)(100u << 16) << 32) / (120u << 16));
	CHECK(E.underruns == 0 && P.bad == 0);
}

/* Take all: song 1 rolls vocals, other, bass, drums (slots 4, 3, 2, 1), one per bar; each
 * switch starts sample-exact on its bar; afterwards the mix is song 1's, sample-exact. Also
 * with 8 ms reads: a voice that fills while its timeline runs still comes in.
 */
static void take_all_at(int lat)
{
	setup(lat, 65536);
	play_from_start();
	run(1300); /* inside bar 2 */
	cue_next(1);
	int j = E.cue;

	CHECK(j >= 0 && E.tl[j].song.lba == LBA(1));
	int64_t press = E.M;

	take_all(ENG_FWD);
	int order[4] = {-1, -1, -1, -1}, no = 0;
	int64_t at[4] = {0};
	bool was[4] = {0};

	for (int b = 0; b < 5000 && no < 4; b++) {
		int64_t m0 = E.M;

		step();
		for (int n = 0; n < 4; n++) {
			struct eng_slot *s = &E.slot[n];
			bool in = s->vb >= 0 && !E.voice[s->vb].hold;

			if (in && !was[n]) {
				int64_t bar = E.M / 96000 * 96000; /* the bar inside this block */

				CHECK(bar >= m0 && bar < E.M);
				CHECK(s->x.left == 24000u - (uint32_t)(E.M - bar));
				CHECK(E.voice[s->vb].ipos == E.tl[j].S);
				order[no] = n;
				at[no++] = bar;
			}
			was[n] = in;
		}
	}
	CHECK(no == 4 && order[0] == 3 && order[1] == 2 && order[2] == 1 && order[3] == 0);
	CHECK(at[0] > press && at[0] - press <= 96000);
	for (int k = 1; k < 4; k++) {
		CHECK(at[k] == at[0] + 96000 * k);
	}
	CHECK(E.tl[j].S == E.M - at[0]);
	run_to(at[3] + 24000 + 4 * ENG_BLOCK);
	int bad = 0;

	for (int b = 0; b < 1500; b++) {
		int64_t m0 = E.M;

		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			int64_t f = m0 + i - at[0];
			float l = 0.0f, r = 0.0f;

			for (int n = 0; n < 4; n++) {
				l += (float)ref[1][n][2 * f];
				r += (float)ref[1][n][2 * f + 1];
			}
			float lm = l * 0.5625f * (1.0f / 32768.0f);

			if (lm > 0.8f || lm < -0.8f) {
				continue;
			}
			bad += out[2 * i] != expect(l) || out[2 * i + 1] != expect(r);
		}
	}
	CHECK(bad == 0);
	CHECK(E.lead == j && voices_used() == 4 && E.switches == 4);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].vb < 0 && E.voice[E.slot[n].va].tl == j && E.slot[n].ptl == 0);
	}
	CHECK(E.underruns == 0 && P.bad == 0);
	/* rwd + Play: back to the previous sources, the same way */
	take_all(ENG_RWD);
	run(6500);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].vb < 0 && E.tl[E.voice[E.slot[n].va].tl].song.lba == LBA(0));
	}
	CHECK(E.tl[E.lead].song.lba == LBA(0) && E.underruns == 0);
}

static void test_take_all(void)
{
	take_all_at(1);
	take_all_at(4);
}

/* Mix-in faders: absolute crossfade with entry pickup by crossing the stored blend. */
static void test_pickup(void)
{
	setup(1, 65536);
	play_from_start();
	run(200);
	cue_next(1);
	int j = E.cue;
	const float x300 = 300.0f / 1023.0f;

	fader(0, 700);
	run(100);
	key(ENG_FWD, true);
	step();
	fader(0, 800);
	step();
	fader(0, 900);
	step();
	CHECK(E.slot[0].vb < 0 && E.slot[0].x.v == 0.0f && E.slot[0].xwait); /* inert */
	fader(0, 0); /* crosses 0 */
	step();
	CHECK(E.slot[0].vb < 0 && !E.slot[0].xwait);
	fader(0, 300);
	step();
	CHECK(E.slot[0].vb >= 0 && E.slot[0].x.v == x300);
	key(ENG_FWD, false); /* parked: a doubled slot */
	run(100);
	CHECK(E.slot[0].vb >= 0 && E.slot[0].x.v == x300);
	fader(0, 700); /* home: the volume, not the blend */
	run(100);
	CHECK(E.slot[0].x.v == x300);
	key(ENG_FWD, true);
	step();
	fader(0, 650);
	step();
	CHECK(E.slot[0].x.v == x300);
	fader(0, 200); /* crosses the stored blend: follows exactly */
	step();
	CHECK(E.slot[0].x.v == 200.0f / 1023.0f);
	fader(0, 1023);
	run(2);
	CHECK(E.slot[0].vb < 0 && E.voice[E.slot[0].va].tl == j); /* complete */
	/* from a fader at the top: bottom, then top completes the swap */
	fader(1, 1000);
	step();
	CHECK(E.slot[1].vb < 0);
	fader(1, 0);
	step();
	fader(1, 1023);
	run(2);
	CHECK(E.slot[1].vb < 0 && E.voice[E.slot[1].va].tl == j);
	key(ENG_FWD, false);
	run(10);
	CHECK(E.underruns == 0 && P.bad == 0 && E.nacks == 0);
}

/* Mix-in Track tap: the swap starts on the next beat; tap again parks, again resumes. */
/* Function + vol past an end goes around: vol- from the first item cues the last, vol+ from
 * the last the first (vol+ is broken on one unit: vol- alone must reach every song); a list of
 * one song has nothing else to cue (nack).
 */
static void test_cue_wrap(void)
{
	setup(1, 65536);
	play_from_start();
	uint32_t nk = E.nacks;

	cue_next(-1);
	CHECK(E.cue_idx == NSONG - 1 && E.cue >= 0 && E.nacks == nk);
	cue_next(-1);
	CHECK(E.cue_idx == NSONG - 2 && E.nacks == nk);
	cue_next(1);
	cue_next(1);
	CHECK(E.cue_idx == 0 && E.nacks == nk);
	eng_set_list(&E, items, 1, 0);
	cue_next(-1);
	CHECK(E.cue_idx == 0 && E.nacks == nk + 1);
	eng_set_list(&E, items, NSONG, 0);
	printf("  cue wraps: vol- from the first cues the last, vol+ from the last the first\n");
}

static int slot_song(int n);

/* Function + Play held: stopped. */
static void transport_off(void)
{
	key(ENG_FN, true);
	run(5);
	key(ENG_PLAY, true);
	run(520);
	key(ENG_PLAY, false);
	run(5);
	key(ENG_FN, false);
	run(300);
	CHECK(!E.playing);
}

/* Skip to the next song: a hand's rocker tap (up to 500 ms) cues it, fwd + Play takes it, under
 * the measured CPU cap: stopped every slot at once, playing a slot a bar.
 */
static void test_skip_song(void)
{
	static const int ms[] = {60, 248, 300, 498, 500};

	for (int i = 0; i < 10; i++) {
		bool play = i >= 5, tapped = ms[i % 5] < 500;

		setup_cap(1);
		run(100);
		if (play) {
			play_from_start();
		}
		uint32_t nk = E.nacks;

		key(ENG_FWD, true);
		run(ms[i % 5] / 2);
		key(ENG_FWD, false);
		run(300);
		CHECK(E.cue_idx == (tapped ? 1 : 0));
		key(ENG_FWD, true);
		run(50);
		key(ENG_PLAY, true);
		run(50);
		key(ENG_PLAY, false);
		run(10);
		key(ENG_FWD, false);
		run(play ? 6000 : 10);
		CHECK(E.nacks == nk && E.playing == play);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(E.slot[n].vb < 0 && E.slot[n].va >= 0 &&
			      (E.tl[E.voice[E.slot[n].va].tl].song.lba == items[1].lba) == tapped);
		}
	}
	/* a song at another tempo: four stretched voices and a crossfade are over the cap, so all four
	 * change together from its cue, at its tempo, on a bar line; back again the same way
	 */
	for (int play = 0; play < 2; play++) {
		setup_cap(1);
		play_from_start();
		run(700);
		if (!play) {
			transport_off();
		}
		for (int i = 0; i < 2; i++) {
			int to = i ? 0 : 2, moved = 0;

			cue_next(-1 + 2 * i); /* around to the last, then to the first */
			CHECK(E.cue_idx == to);
			take_all(ENG_FWD);
			for (int b = 0; b < 4000 && slot_song(0) != to; b++) {
				step();
				moved += slot_song(1) == to || slot_song(2) == to || slot_song(3) == to;
			}
			for (int n = 0; n < ENG_SLOTS; n++) {
				CHECK(slot_song(n) == to && E.slot[n].vb < 0);
			}
			CHECK(moved <= 1 && E.bpm == (to ? 100u : 120u) << 16 && E.bpm_steps == 0 && E.playing == play);
			CHECK(E.tl[E.voice[E.slot[0].va].tl].inc_q == (uint64_t)1 << 32);
			CHECK(E.tl[E.voice[E.slot[0].va].tl].S <= ENG_BLOCK && E.g0_k == 0);
			run(500);
			CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
		}
		CHECK(E.nacks == 0 && E.refusals == 0 && E.underruns == 0 && P.bad == 0);
	}
	printf("  skip: a rocker tap under 500 ms cues, fwd + Play takes all four, stopped or playing, another tempo too\n");
}

static void test_swap(void)
{
	setup(1, 65536);
	play_from_start();
	cue_next(1);
	run_to(24000 * 20 + 9600); /* 0.4 beat past a beat */
	key(ENG_FWD, true);
	step();
	tap(ENG_T2);
	struct eng_slot *s = &E.slot[1];

	CHECK(s->vb >= 0 && E.voice[s->vb].hold && E.voice[s->vb].start == 24000 * 21);
	CHECK(E.npend == 1 && E.led[1] == 0); /* pending: lit -> off */
	run_to(24000 * 21 + 960 * 10);
	CHECK(!E.voice[s->vb].hold && s->x.v > 0.0f && s->x.v < 1.0f);
	tap(ENG_T2); /* park */
	float xp = s->x.v;

	run(200);
	CHECK(s->x.v == xp && s->vb >= 0);
	tap(ENG_T2); /* resume */
	run(30);
	CHECK(s->x.v > xp);
	for (int b = 0; b < 400 && s->vb >= 0; b++) {
		step();
	}
	CHECK(s->vb < 0 && E.tl[E.voice[s->va].tl].song.lba == LBA(1));
	key(ENG_FWD, false);
	run(5);
	CHECK(E.underruns == 0 && P.bad == 0);
}

/* The roll: rocker held untouched for a bar starts it on the next bar; letting go parks its
 * crossfade (a doubled slot) and drops the queued step; holding again continues.
 */
static void test_roll(void)
{
	setup(1, 65536);
	play_from_start();
	cue_next(1);
	int j = E.cue;

	run_to(96000 + 48000);
	key(ENG_FWD, true);
	run(1002); /* one bar untouched */
	CHECK(E.roll != 0 && E.slot[3].vb >= 0 && E.voice[E.slot[3].vb].start == 96000 * 3);
	run_to(96000 * 3 + 9600);
	key(ENG_FWD, false);
	step();
	struct eng_slot *s = &E.slot[3];
	float xp = s->x.v;

	CHECK(E.roll == 0 && s->vb >= 0 && xp > 0.0f && xp < 1.0f && E.npend == 0);
	run(2000);
	CHECK(s->x.v == xp && E.slot[2].vb < 0 && voices_used() == 5);
	key(ENG_FWD, true); /* hold again: a bar later the roll continues */
	for (int b = 0; b < 8000 && E.lead != j; b++) {
		step();
	}
	CHECK(E.lead == j);
	run(1000);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].vb < 0 && E.voice[E.slot[n].va].tl == j);
	}
	key(ENG_FWD, false);
	run(5);
	CHECK(E.underruns == 0 && P.bad == 0);
}

/* 8 voices: four faders crossfading at once never jump and never underrun; over the
 * measured budget a new voice is refused (nack) and nothing else changes.
 */
static void test_eight(void)
{
	uint32_t x = 12345;

	setup(1, 65536);
	play_from_start();
	cue_next(1);
	key(ENG_FWD, true);
	step();
	faders(0, 0, 0, 0);
	step();
	faders(512, 512, 512, 512);
	run(200);
	CHECK(voices_used() == 8);
	float maxstep = 0.0f;

	for (int b = 0; b < 2500; b++) {
		if (b % 4 == 0) { /* every 8 ms: each fader moves up to 40 counts */
			for (int n = 0; n < 4; n++) {
				x ^= x << 13;
				x ^= x >> 17;
				x ^= x << 5;
				int v = (int)E.fpos[n] + (int)(x % 81) - 40;

				fader(n, v < 100 ? 100 : v > 900 ? 900 : v);
			}
		}
		step();
		for (int n = 0; n < 4; n++) {
			float d = E.slot[n].x.left ? E.slot[n].x.dv : 0.0f;

			d = d < 0.0f ? -d : d;
			maxstep = d > maxstep ? d : maxstep;
		}
	}
	CHECK(maxstep <= 40.0f / 1023.0f / 96.0f * 1.001f);
	CHECK(voices_used() == 8 && E.underruns == 0 && P.bad == 0);
	key(ENG_FWD, false);
	printf("  eight: %u reads for 8 voices x 5 s\n", E.reads);

	setup(1, 65536);
	play_from_start();
	cue_next(1);
	eng_post_io(&E, (struct eng_ev){.type = ENG_EV_RATE, .v = 600}); /* 360 blk/s: 3.8 voices */
	key(ENG_FWD, true);
	step();
	fader(0, 0);
	step();
	fader(0, 600);
	step();
	CHECK(E.nacks == 1 && E.slot[0].vb < 0 && E.slot[0].xdead && voices_used() == 4);
	fader(0, 900);
	step();
	CHECK(E.nacks == 1 && E.slot[0].vb < 0);
	tap(ENG_PLAY); /* take all: refused too, again on each bar it retries */
	run(1100);
	CHECK(E.nacks >= 2 && voices_used() == 4);
	key(ENG_FWD, false);
	run(10);
	CHECK(E.underruns == 0);
}

/* Function + a vol key: the master volume, as anywhere; nothing is cued. */
static void test_fn_vol(void)
{
	int v0, c0, i0;

	setup(0, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	v0 = E.mvol;
	c0 = E.cue;
	i0 = (int)E.cue_idx;
	key(ENG_FN, true);
	step();
	tap(ENG_VDN);
	run(5);
	key(ENG_FN, false);
	step();
	CHECK(E.mvol == v0 - 1 && E.cue == c0 && E.cue_idx == i0 && E.nacks == 0);
}

/* Stopped, silent and untouched for a second the mix rests (zeros, nothing rendered); a start
 * after the rest is the samples of a start without one.
 */
static uint32_t hash_out(uint32_t h);

static void test_rest(void)
{
	uint32_t h[2];

	for (int k = 0; k < 2; k++) {
		setup(0, 65536);
		faders(1023, 1023, 1023, 1023);
		for (int i = 0; i < 2000; i++) {
			E.quiet = k ? 0 : E.quiet;
			step();
		}
		CHECK(k || E.quiet >= 500);
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			CHECK(out[i] == 0);
		}
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		CHECK(E.quiet == 0);
		h[k] = 0;
		for (int i = 0; i < 500; i++) {
			step();
			h[k] = hash_out(h[k]);
		}
	}
	CHECK(h[0] == h[1] && h[0] != 0);
}

/* Rocker tap at home: nothing moves (the phase nudge is gone); with the Play loop on it sets
 * the loop's length, rwd half and fwd double, within 1/32 beat .. the longest; a hold is the
 * mix-in, not a length.
 */
static void test_rocker_len(void)
{
	setup(0, 65536);
	play_from_start();
	run(500);
	int64_t d0 = E.tl[0].S - E.M, g0 = E.g0_q;

	tap(ENG_FWD);
	run(20);
	tap(ENG_RWD);
	run(20);
	CHECK(E.tl[0].S - E.M == d0 && E.g0_q == g0 && !E.loop_on && E.nacks == 0);
	tap(ENG_PLAY); /* a loop, latched */
	run(600);
	CHECK(E.loop_on);
	int e0 = E.loop_e;
	int64_t len = E.tl[0].lz - E.tl[0].la;

	tap(ENG_RWD);
	run(300);
	CHECK(E.loop_on && E.loop_e == e0 - 1 && E.tl[0].lz - E.tl[0].la == len / 2);
	CHECK(E.tl[0].S >= E.tl[0].la && E.tl[0].S < E.tl[0].lz && E.underruns == 0); /* no jump, no gap */
	tap(ENG_FWD);
	run(300);
	tap(ENG_FWD);
	run(300);
	CHECK(E.loop_e == e0 + 1 && E.tl[0].lz - E.tl[0].la == len * 2);
	for (int i = 0; i < 12; i++) { /* the shortest: 1/32 beat, and no further */
		tap(ENG_RWD);
		run(40);
	}
	CHECK(E.loop_e == -5 && E.loop_on);
	key(ENG_FWD, true);
	run(260); /* a hold: the mix-in layer, the length stays */
	key(ENG_FWD, false);
	run(20);
	CHECK(E.loop_e == -5);
	key(ENG_PLAY, true); /* Play held + a vol key: nothing (it was the length) */
	run(5);
	tap(ENG_VUP);
	run(40);
	CHECK(E.loop_e == -5);
	key(ENG_PLAY, false);
	run(5);
	CHECK(E.underruns == 0);
}

/* Function + rwd / fwd tapped: the song speed a step down / up on the next beat, the tempo and
 * the songs together, and back to exactly x 1; past the last step a nack; with the brake a set
 * option, rwd held past a tap is the brake and a tap is still the speed.
 */
static void test_speed_steps(void)
{
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE; /* (a chord set's Function + rocker is the chords') */
	E.cfg.fn_brake = false;
	play_from_start();
	run(500);
	uint32_t bpm = E.bpm;
	uint64_t inc = E.tl[0].inc_q;

	key(ENG_FN, true);
	run(5);
	tap(ENG_RWD);
	run(400); /* a beat point passed */
	CHECK(E.spd_i == -1 && E.bpm == (uint32_t)((uint64_t)bpm * 49152u >> 16) && E.tl[0].inc_q < inc);
	CHECK(E.tape == 0); /* no brake: the set has none */
	tap(ENG_RWD);
	run(400);
	tap(ENG_RWD);
	run(400);
	CHECK(E.spd_i == -3 && E.bpm == bpm / 2);
	int nk = (int)E.nacks;

	tap(ENG_RWD); /* no step below */
	run(50);
	CHECK(E.spd_i == -3 && (int)E.nacks == nk + 1 && E.nk.why == ENG_NK_RANGE && !E.nk.ask);
	for (int i = 0; i < 3; i++) {
		tap(ENG_FWD);
		run(600);
	}
	CHECK(E.spd_i == 0 && E.bpm == bpm && E.tl[0].inc_q == inc); /* x 1, exactly */
	tap(ENG_FWD);
	run(400);
	CHECK(E.spd_i == 1 && E.bpm == (uint32_t)((uint64_t)bpm * 87381u >> 16));
	tap(ENG_RWD);
	run(400);
	CHECK(E.spd_i == 0 && E.bpm == bpm);
	key(ENG_RWD, true); /* held: nothing without the option */
	run(260);
	CHECK(E.tape == 0);
	key(ENG_RWD, false);
	run(20);
	CHECK(E.spd_i == 0);
	E.cfg.fn_brake = true;
	key(ENG_RWD, true);
	run(100);
	CHECK(E.tape == 0); /* not yet: a tap's time */
	run(160);
	CHECK(E.tape != 0); /* the brake */
	key(ENG_RWD, false);
	run(400);
	CHECK(E.tape == 0 && E.spd_i == 0); /* let go: back, and no speed step */
	tap(ENG_RWD);
	run(400);
	CHECK(E.spd_i == -1 && E.tape == 0);
	tap(ENG_FWD);
	run(400);
	key(ENG_FN, false);
	run(20);
	CHECK(E.spd_i == 0 && E.underruns == 0);
}

/* Track held + rwd: that stem at half speed when the Track is let go; + fwd: reversed; the vol
 * keys under a held Track do nothing.
 */
static void test_track_rocker(void)
{
	setup(1, 65536);
	play_from_start();
	run(700); /* (reversed below a bar or more in: under a bar it is refused) */
	key(ENG_T2, true);
	run(5);
	tap(ENG_VDN);
	tap(ENG_VUP);
	run(40);
	CHECK(!E.slot[1].phalf && !E.slot[1].prev);
	tap(ENG_RWD);
	CHECK(E.slot[1].phalf && !E.slot[1].half);
	key(ENG_T2, false);
	run(600);
	CHECK(E.slot[1].half && !E.slot[1].rev && !E.slot[1].cut && !E.slot[0].half);
	key(ENG_T2, true);
	run(5);
	tap(ENG_RWD);
	tap(ENG_FWD);
	key(ENG_T2, false);
	run(600);
	CHECK(!E.slot[1].half && E.slot[1].rev && E.nacks == 0);
}

/* ---- a reversed slot plays a loop of the bars before its place ---- */

static void spd_song(uint8_t bits);
static void scene_make(int k, const int *song, const int *stem, const uint8_t *fl,
		       const uint8_t *mac, uint32_t bpm, uint8_t lead, uint8_t loop, uint8_t lmask,
		       const uint8_t *lanes, const uint8_t *chains);
static void scene_list(int n);
static void cue_scene(void);
static void play_triple(void);
static int slot_song(int n);
static int model_now(void);

/* Track t held, fwd (reverse) and / or rwd (half speed) tapped, held `hold` blocks more, let go. */
static void rev_hold(int t, bool rev, bool half, int hold)
{
	key(t, true);
	run(5);
	if (rev) {
		tap(ENG_FWD);
	}
	if (half) {
		tap(ENG_RWD);
	}
	run(hold);
	key(t, false);
	run(2);
}

static int64_t vplace(const struct eng_voice *v)
{
	return (int64_t)((uint64_t)v->ipos << 32) + (int64_t)v->frac * v->dir;
}

/* A bar of the grid in voice v's track frames, Q32.32. */
static uint64_t vbar(const struct eng_voice *v)
{
	return ((E.beat_q * E.bpb) >> 16) * (E.tl[v->tl].inc_q >> 16);
}

static uint64_t vrl(const struct eng_voice *v) /* its reversed loop's length, Q32.32 (0: in none) */
{
	return v->rl ? (uint64_t)v->rl << 32 | (uint32_t)v->rq << 16 : 0;
}

/* Un-reversed, a voice turns onto its song when the song's blocks there are in its ring: the
 * blocks until it has (0: at once).
 */
static int rev_late(const struct eng_voice *v)
{
	int n = 0;

	for (; n < 400 && (v->dir < 0 || vrl(v)); n++) {
		step();
	}
	return n;
}

/* A voice in its reversed loop against the clock: it was at place p0 at master frame m0 and has
 * gone back inc a frame since, around the loop. Frames it is off by (the loop's jump carries the
 * part of a frame its length has: under a frame either way).
 */
static double rev_off(const struct eng_voice *v, int64_t p0, int64_t m0, uint64_t inc)
{
	unsigned __int128 d = (unsigned __int128)(uint64_t)(E.M - m0) * inc % vrl(v);
	int64_t x = vplace(v) - (p0 - (int64_t)(uint64_t)d);

	x = x > (int64_t)(vrl(v) / 2) ? x - (int64_t)vrl(v) : x < -(int64_t)(vrl(v) / 2) ? x + (int64_t)vrl(v) : x;
	return (double)x / 4294967296.0;
}

/* ... over n blocks from here: the most it is off by, in frames. *quiet counts the blocks its
 * voice was not sounding in full (an underrun, a cut), *lo takes its lowest place.
 */
static double rev_run(int slot, int n, bool half, int *quiet, int64_t *lo)
{
	const struct eng_voice *v = &E.voice[E.slot[slot].va];
	uint64_t inc = E.tl[v->tl].inc_q >> half;
	int64_t p0 = vplace(v), m0 = E.M;
	double worst = 0.0;

	for (int b = 0; b < n; b++) {
		step();
		double x = rev_off(v, p0, m0, inc);

		x = x < 0.0 ? -x : x;
		worst = x > worst ? x : worst;
		*quiet += v->under || v->uf < 1.0f || E.slot[slot].mute.v < 1.0f;
		*lo = v->ipos < *lo ? v->ipos : *lo;
		worst = v->ipos > v->ra && v->ipos <= v->ra + (int64_t)(vrl(v) >> 32) + 1 && v->dir < 0 ? worst : 1e9;
	}
	return worst;
}

/* Reversed, a slot plays the 4 bars of song before the place it was at, backward, again and again,
 * in time with the stems that play forward: at x 1 (a bar is 96,000 frames) what it plays in one
 * pass is what it plays in the next, sample for sample, 4 bars on; its place is where the clock
 * says, in every block. With a read every block, every 4 and every 8: no underrun at the loop's
 * jump, the voice never silent. The gesture again: it is back where the song is.
 */
static void test_rev_loop(void)
{
	static int16_t pass[4000][ENG_BLOCK * 2];

	for (int lat = 0; lat < 8; lat += lat ? 4 : 3) {
		int quiet = 0, diff = 0;
		int64_t lo = INT64_MAX;

		setup(lat, 65536);
		play_from_start();
		faders(0, 1023, 0, 0);
		run(4100);
		rev_hold(ENG_T2, true, false, 80);
		const struct eng_voice *v = &E.voice[E.slot[1].va];
		uint32_t und = E.underruns;

		CHECK(E.slot[1].rev && !E.slot[1].half && v->dir < 0 && E.nacks == 0);
		CHECK(vrl(v) == (uint64_t)(4 * 96000) << 32 && v->ra > 0 && v->ra + 4 * 96000 <= E.tl[0].S);
		run(30);
		int64_t p0 = vplace(v), m0 = E.M;
		double worst = 0.0;

		for (int b = 0; b < 8000; b++) { /* two passes */
			step();
			double x = rev_off(v, p0, m0, E.tl[0].inc_q);

			worst = (x < 0.0 ? -x : x) > worst ? (x < 0.0 ? -x : x) : worst;
			quiet += v->under || v->uf < 1.0f;
			lo = v->ipos < lo ? v->ipos : lo;
			if (b < 4000) {
				memcpy(pass[b], out, sizeof(pass[b]));
			} else {
				diff += memcmp(pass[b - 4000], out, sizeof(pass[0])) != 0;
			}
		}
		CHECK(worst == 0.0 && diff == 0 && quiet == 0 && lo > v->ra && E.underruns == und && E.nacks == 0);
		CHECK(lat == 7 || und == 0); /* (the turn itself at a read every 8: as before, not the loop's) */
		rev_hold(ENG_T2, true, false, 80);
		CHECK(!E.slot[1].rev && rev_late(v) <= 14 && v->dir == 1 && !vrl(v) && v->ipos == E.tl[0].S && !v->under);
		run(300);
		CHECK(v->ipos == E.tl[0].S && !v->under && E.underruns == und && E.nacks == 0);
	}
	printf("  reverse: a 4-bar loop from the place it was at, sample for sample the same each pass, a read every 1, 4, 8\n");
}

/* At a tempo where a bar is not a whole number of frames (the song resampled): 10 passes of a
 * 1-bar loop, at full and at half speed, and the slot is where the clock says to the frame: the
 * part of a frame is carried from pass to pass, the loop does not drift against the grid.
 */
static void test_rev_time(void)
{
	for (int k = 0; k < 2; k++) {
		int quiet = 0;
		int64_t lo = INT64_MAX;

		make_songs();
		le32(img + 20, (uint32_t)(97.37 * 65536.0)); /* song 0 at 97.37 BPM: a bar of 118,311.6 frames */
		le32(img + 508, eng_crc32(img, 508));
		setup(1, 65536);
		play_from_start();
		run(1600);
		rev_hold(ENG_T2, true, k, 80);
		const struct eng_voice *v = &E.voice[E.slot[1].va];

		CHECK(E.slot[1].rev && E.slot[1].half == k && vrl(v) == (vbar(v) & ~(uint64_t)0xffff) && (uint32_t)vrl(v) != 0 && v->ra >= 0);
		run(20);
		double w = rev_run(1, k ? 9900 : 12400, k, &quiet, &lo);

		CHECK(E.tl[0].inc_q == (uint64_t)1 << 32 && v->frac == 0); /* (x 1: whole frames, the carry is the loop's own) */
		CHECK(w < 1.0 && quiet == 0 && lo > v->ra && v->ra >= 0 && E.underruns == 0 && E.nacks == 0);
		printf("  reverse at %s speed, a bar of %.3f frames: off by %.3f frames at most over %d passes\n",
		       k ? "half" : "full", (double)vrl(v) / 4294967296.0, w, k ? 4 : 10);
	}
	make_songs();
}

/* Near the song's start the loop is the whole bars there are; under a bar in, the gesture is
 * refused (the flash) and nothing changes, half speed asked with it included. The slot never
 * goes back past the song's start: its lowest place is inside its loop, and it sounds in every
 * block (it ran back past the start and was silent from there on).
 */
static void test_rev_start(void)
{
	int quiet = 0, silent = 0;
	int64_t lo = INT64_MAX;

	setup(1, 65536);
	play_from_start();
	faders(0, 1023, 0, 0);
	run(600);
	const struct eng_voice *v = &E.voice[E.slot[1].va];

	rev_hold(ENG_T2, true, false, 40);
	CHECK(!E.slot[1].rev && !E.slot[1].prev && E.nacks == 1 && E.nk.why == ENG_NK_RANGE);
	CHECK(v->dir == 1 && !vrl(v) && v->ipos == E.tl[0].S);
	rev_hold(ENG_T2, true, true, 40);
	CHECK(!E.slot[1].rev && !E.slot[1].half && !E.slot[1].phalf && E.nacks == 2 && v->ipos == E.tl[0].S);
	run_to(96000 + 96 * 60); /* just past a bar by the time the Track is let go */
	rev_hold(ENG_T2, true, false, 40);
	CHECK(E.slot[1].rev && vrl(v) == (uint64_t)96000 << 32 && v->ra >= 0 && v->ra < 96 * 110 && E.nacks == 2);
	for (int b = 0; b < 3500; b++) { /* three passes and a half */
		float lv = 0.0f;

		step();
		for (int i = 2; i < 2 * ENG_BLOCK; i++) {
			lv += (float)(out[i] - out[i - 2]) * (float)(out[i] - out[i - 2]);
		}
		silent += lv == 0.0f;
		quiet += v->under;
		lo = v->ipos < lo ? v->ipos : lo;
	}
	CHECK(lo > v->ra && lo <= v->ra + 96 && silent == 0 && quiet == 0 && E.underruns == 0);
	rev_hold(ENG_T2, true, false, 40);
	CHECK(!E.slot[1].rev && rev_late(v) <= 4 && v->ipos == E.tl[0].S);

	setup(1, 65536);
	play_from_start();
	run_to(240000 - 96 * 50); /* 2.5 bars in: 2 bars */
	rev_hold(ENG_T2, true, false, 40);
	v = &E.voice[E.slot[1].va];
	CHECK(E.slot[1].rev && vrl(v) == (uint64_t)(2 * 96000) << 32 && v->ra > 96000 / 2 - 96 * 10 && v->ra < 96000 / 2 + 96 * 10);
	lo = INT64_MAX;
	CHECK(rev_run(1, 4500, false, &quiet, &lo) == 0.0 && lo > v->ra && quiet == 0 && E.underruns == 0 && E.nacks == 0);
}

/* Half speed with it: the same 4 bars at half the rate (8 bars long), also when half speed is
 * taken or let go while reversed (the slot stays in its loop, where it is). Un-reversed, the slot
 * is back where the song is, in phase, also with half speed kept: it plays on at half speed from
 * there, never from inside its loop. The reset (Play tapped three times) the same.
 */
static void test_rev_half(void)
{
	int quiet = 0;
	int64_t lo = INT64_MAX;

	setup(1, 65536);
	play_from_start();
	run(4300);
	rev_hold(ENG_T2, true, true, 80);
	const struct eng_voice *v = &E.voice[E.slot[1].va];
	int64_t ra = v->ra;

	CHECK(E.slot[1].rev && E.slot[1].half && vrl(v) == (uint64_t)(4 * 96000) << 32);
	run(20);
	CHECK(rev_run(1, 2000, true, &quiet, &lo) == 0.0);
	rev_hold(ENG_T2, false, true, 80); /* half speed let go: still in its loop */
	CHECK(E.slot[1].rev && !E.slot[1].half && v->ra == ra && v->dir < 0);
	CHECK(rev_run(1, 1500, false, &quiet, &lo) == 0.0);
	rev_hold(ENG_T2, false, true, 80);
	CHECK(E.slot[1].rev && E.slot[1].half && v->ra == ra);
	CHECK(rev_run(1, 1500, true, &quiet, &lo) == 0.0 && quiet == 0 && lo > ra);
	rev_hold(ENG_T2, true, false, 80); /* forward again, half speed kept: from where the song is */
	CHECK(!E.slot[1].rev && E.slot[1].half && rev_late(v) == 0 && v->dir == 1 && !vrl(v) && !v->under);
	CHECK(E.tl[0].S - v->ipos >= 0 && E.tl[0].S - v->ipos <= 3 * 48);
	run(500);
	CHECK(E.tl[0].S - v->ipos >= 500 * 48 && E.tl[0].S - v->ipos <= 503 * 48 && E.underruns == 0 && E.nacks == 0);
	rev_hold(ENG_T2, true, false, 80);
	CHECK(E.slot[1].rev && E.slot[1].half && v->ra + 4 * 96000 <= E.tl[0].S - 500 * 48); /* (its own place's bars) */
	run(700);
	play_triple(); /* the reset: forward, full speed, where the song is */
	CHECK(!E.slot[1].rev && !E.slot[1].half && v->dir == 1 && !vrl(v) && v->ipos == E.tl[0].S);
	CHECK(E.underruns == 0 && E.nacks == 0);
	rev_hold(ENG_T2, true, false, 80); /* reversed at full speed, the gesture again: in phase */
	run(900);
	rev_hold(ENG_T2, true, false, 80);
	CHECK(!E.slot[1].rev && rev_late(v) == 0 && v->ipos == E.tl[0].S && v->frac == E.tl[0].sfrac && !v->under && E.underruns == 0);
}

/* A song speed's step while a slot is reversed. Baked: the loop is the same bars of the song on
 * the new track, the slot plays through the step and is in time on it. Resampled (the song has
 * no tracks for the step): the same frames at the new rate. A read every block, every 4, every 8.
 */
static void test_rev_speed(void)
{
	for (int k = 0; k < 6; k++) {
		int lat = k % 3 ? 4 * (k % 3) - 1 : 0, quiet = 0;
		int64_t lo = INT64_MAX;
		bool baked = k < 3;

		if (baked) {
			spd_song(0x08);
		} else {
			make_songs();
		}
		setup(lat, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(2300);
		rev_hold(ENG_T2, true, false, 80);
		const struct eng_voice *v = &E.voice[E.slot[1].va];
		uint64_t rl = vrl(v);
		uint32_t und = E.underruns;

		CHECK(E.slot[1].rev && rl == (uint64_t)(2 * 96000) << 32);
		run(300);
		/* (resampled at a read every 8: a step down. Up, four stems at x 1.33 are all the test
		 * card reads at that rate, and the loop's jump, a read of its own, underruns)
		 */
		int up = baked || lat < 7 ? 1 : -1;

		key(ENG_FN, true);
		run(5);
		tap(up > 0 ? ENG_FWD : ENG_RWD);
		key(ENG_FN, false);
		for (int b = 0; b < 700; b++) {
			step();
			quiet += E.spd_dip || v->under || v->uf < 1.0f || E.slot[1].mute.v < 1.0f;
		}
		CHECK(E.spd_i == up && E.tl[0].bstep == baked && !E.bpm_steps && quiet == 0);
		int64_t d = (int64_t)(vrl(v) - 2 * vbar(v));

		CHECK(baked ? d > -((int64_t)2 << 32) && d < ((int64_t)2 << 32) && vrl(v) < rl : vrl(v) == rl);
		CHECK(E.tl[0].inc_q == (baked ? (uint64_t)1 << 32 : E.tl[0].inc_q) && v->ra > 0);
		double w = rev_run(1, up > 0 ? 3500 : 5800, false, &quiet, &lo); /* two passes and more */

		CHECK(w < 1.0 && quiet == 0 && lo > v->ra && E.underruns == und && E.nacks == 0);
		rev_hold(ENG_T2, true, false, 80);
		CHECK(!E.slot[1].rev && rev_late(v) <= 14);
		run(300);
		CHECK(v->ipos == E.tl[0].S && !v->under && E.underruns == und);
	}
	make_songs();
}

/* The Play loop with a slot reversed: the slot keeps its own loop (in time, no underrun), the
 * others go round the Play loop; un-reversed, it joins them inside it.
 */
static void test_rev_play_loop(void)
{
	int worst = 0, others = 0;

	for (int lat = 0; lat < 8; lat += lat ? 4 : 3) {
		int quiet = 0;
		int64_t lo = INT64_MAX;

		setup(lat, 65536);
		play_from_start();
		run(2300);
		rev_hold(ENG_T2, true, false, 80);
		const struct eng_voice *v = &E.voice[E.slot[1].va], *f = &E.voice[E.slot[0].va];
		uint32_t und = E.underruns;

		run(200);
		tap(ENG_PLAY);
		run(100);
		CHECK(E.loop_on && E.loop_latch && E.tl[0].lp && E.slot[1].rev);
		double w = rev_run(1, 4500, false, &quiet, &lo); /* its loop's jump twice, the Play loop's 18 times */

		CHECK(w == 0.0 && quiet == 0 && lo > v->ra && E.underruns == und && E.nacks == 0);
		CHECK(f->ipos == E.tl[0].S && f->ipos >= E.tl[0].la && f->ipos < E.tl[0].lz && E.loop_on);
		rev_hold(ENG_T2, true, false, 80);
		int late = rev_late(v);

		CHECK(!E.slot[1].rev && late <= 14 && v->ipos == E.tl[0].S && E.loop_on && E.underruns == und);
		quiet = 0;
		for (int b = 0; b < 600; b++) {
			step();
			quiet += v->under || v->uf < 1.0f;
		}
		CHECK(v->ipos == E.tl[0].S && v->ipos >= E.tl[0].la && v->ipos < E.tl[0].lz && quiet == 0);
		/* (a read every 8: four stems in a 1-beat loop are near all the test card reads at that
		 * rate; a ring that has to fill again can leave all four short at the loop's wrap from then
		 * on, as it did before this rule. Counted, not bounded; none at every block and every 4)
		 */
		CHECK(lat == 7 || E.underruns == und);
		others = lat == 7 ? (int)(E.underruns - und) : others;
		worst = late > worst ? late : worst;
	}
	printf("  reverse under a Play loop: its own loop kept in time; back in the Play loop with no underrun, %d ms late at most (a read every 8: %d underruns of the 4 stems at the loop's wrap in the 1.2 s after)\n",
	       2 * worst, others);
}

/* Un-reversed, a slot never drops out: it goes on in its loop until the song's blocks where it
 * goes are in its ring, then turns (it jumped to blocks not read: at a read every 4 and every 8
 * one to three underruns each time). They are read from when the un-reverse is known: the Track
 * held with fwd tapped, the reset's beat, a snap-back's hold. By the gesture with the Track let go
 * at once and held up to 0.2 s, by the reset and by a scene (no notice), in a Play loop and out of
 * one, a read every block, every 4, every 8: no underrun, the slot where the song is, and how
 * late it turned.
 */
static void test_rev_back(void)
{
	static const int scene_song[4] = {0, 0, 0, 0}, scene_stem[4] = {0, 1, 2, 3};
	int worst[3][8] = {{0}};

	for (int k = 0; k < 2 * 3 * 17; k++) {
		int lat = k % 3 ? 4 * (k % 3) - 1 : 0, how = k / 6 < 15 ? 0 : k / 6 - 14, late;
		bool loop = k / 3 & 1;

		if (how == 2 && loop) {
			continue; /* (a scene waits for its bar: none comes round in a 1-beat loop) */
		}

		setup(lat, 65536);
		if (how == 2) {
			scene_make(0, scene_song, scene_stem, NULL, NULL, 0, 255, 0, 0, NULL, NULL);
			scene_list(1);
		}
		play_from_start();
		run(4300);
		rev_hold(ENG_T2, true, false, 80);
		const struct eng_voice *v = &E.voice[E.slot[1].va];

		run(700 + 11 * (k / 6));
		if (loop) {
			tap(ENG_PLAY);
			run(300);
		}
		uint32_t und = E.underruns;

		CHECK(E.slot[1].rev && vrl(v) && und == 0);
		if (how == 0) {
			rev_hold(ENG_T2, true, false, 7 * (k / 6));
		} else if (how == 1) {
			for (int i = 0; i < 3; i++) { /* the reset: on the next beat */
				key(ENG_PLAY, true);
				run(4);
				key(ENG_PLAY, false);
				run(8);
			}
		} else {
			cue_scene();
			take_all(ENG_FWD);
		}
		for (int b = 0; b < 1200 && E.slot[1].rev; b++) {
			step();
		}
		late = rev_late(v);
		CHECK(!E.slot[1].rev && late <= 14 && v->dir == 1 && !vrl(v) && !v->rj && v->ipos == E.tl[0].S && !v->under);
		run(600);
		CHECK(v->ipos == E.tl[0].S && !v->under && E.underruns == und && E.nacks == 0);
		worst[how][lat] = late > worst[how][lat] ? late : worst[how][lat];
	}
	printf("  un-reversed with no underrun, late at most (a read every 1 / 4 / 8): the gesture %d / %d / %d ms, the reset %d / %d / %d, a scene %d / %d / %d\n",
	       2 * worst[0][0], 2 * worst[0][3], 2 * worst[0][7], 2 * worst[1][0], 2 * worst[1][3], 2 * worst[1][7],
	       2 * worst[2][0], 2 * worst[2][3], 2 * worst[2][7]);
}

/* A song taken into a reversed slot: its voice starts in a loop of the bars before where it comes
 * in; under a bar into the new song there is none, so the slot is un-reversed there (the flash)
 * and the new song plays forward.
 */
static void test_rev_take(void)
{
	setup(1, 65536);
	play_from_start();
	run(4300);
	rev_hold(ENG_T2, true, false, 80);
	CHECK(E.slot[1].rev && E.nacks == 0);
	cue_next(1);
	key(ENG_FWD, true);
	step();
	tap(ENG_T1); /* the next song starts on slot 1 */
	run(1800);
	tap(ENG_T2); /* ... and comes into the reversed slot a bar and more in */
	for (int b = 0; b < 1500 && (E.slot[1].vb >= 0 || slot_song(1) != 1); b++) {
		step();
	}
	const struct eng_voice *v = &E.voice[E.slot[1].va];
	int quiet = 0;
	int64_t lo = INT64_MAX;

	CHECK(slot_song(0) == 1 && slot_song(1) == 1 && E.slot[1].rev && E.nacks == 0);
	CHECK(v->dir < 0 && vrl(v) == (uint64_t)(2 * 96000) << 32 && v->ra >= 0 && v->ra + 2 * 96000 <= E.tl[v->tl].S);
	CHECK(rev_run(1, 1500, false, &quiet, &lo) == 0.0 && lo > v->ra && E.underruns == 0);
	key(ENG_FWD, false);

	setup(1, 65536);
	play_from_start();
	run(4300);
	rev_hold(ENG_T2, true, false, 80);
	cue_next(1);
	key(ENG_FWD, true);
	step();
	int late = 0; /* blocks the voice that goes out stays in its loop: until its song's blocks are read */

	tap(ENG_T2); /* the next song starts on the reversed slot: under a bar in */
	for (int b = 0; b < 1500 && (E.slot[1].vb >= 0 || slot_song(1) != 1); b++) {
		step();
		for (int i = 0; i < 2; i++) { /* both voices forward on their songs from the switch on */
			int n = i ? E.slot[1].vb : E.slot[1].va;

			CHECK(n < 0 || E.voice[n].hold || E.slot[1].rev || E.voice[n].rj || (E.voice[n].dir == 1 && E.voice[n].ipos == E.tl[E.voice[n].tl].S));
			late += n >= 0 && !E.slot[1].rev && E.voice[n].rj;
		}
	}
	v = &E.voice[E.slot[1].va];
	CHECK(slot_song(1) == 1 && !E.slot[1].rev && E.nacks == 1 && E.nk.why == ENG_NK_RANGE);
	CHECK(v->dir == 1 && !vrl(v) && v->ipos == E.tl[v->tl].S && E.underruns == 0 && late <= 4);
	key(ENG_FWD, false);
}

/* A voice outside its song costs no more than the model counts for it. The model counts a voice
 * the same inside its song and outside; on the host what it costs is the samples it renders one
 * at a time and the frames it decodes. Past its song's end (at half speed, the others gone to
 * the next song), and reversed there (the part of its loop past the end): none of either, where
 * a voice inside its song has both; in the part of the loop inside the song it sounds, and the
 * loop's jump back past the end is no underrun.
 */
extern uint32_t eng_prof_dec, eng_prof_blk, eng_prof_gen;

static void test_rev_outside(void)
{
	uint32_t g0, d0, gin, din, gout, dout;
	int loud = 0, model;

	setup(1, 65536);
	play_from_start();
	faders(0, 1023, 0, 0);
	run(12000);
	const struct eng_voice *v = &E.voice[E.slot[1].va];

	cue_next(1);
	key(ENG_FWD, true);
	step();
	tap(ENG_T1); /* slot 1 to the next song: the mix plays on past this song's end */
	run(1200);
	key(ENG_FWD, false);
	CHECK(slot_song(0) == 1 && slot_song(1) == 0);
	rev_hold(ENG_T2, false, true, 40);
	CHECK(E.slot[1].half && E.nacks == 0);
	g0 = eng_prof_gen;
	d0 = eng_prof_dec;
	model = model_now();
	run(200);
	gin = eng_prof_gen - g0;
	din = eng_prof_dec - d0;
	CHECK(v->ipos < (int64_t)v->frames - 96000 && din > 200 * 40);
	while (v->ipos <= (int64_t)v->frames + 2 && E.M < 40 * 48000) {
		step();
	}
	CHECK(E.playing && v->tl >= 0 && v->ipos > (int64_t)v->frames);
	g0 = eng_prof_gen;
	d0 = eng_prof_dec;
	run(200);
	gout = eng_prof_gen - g0;
	dout = eng_prof_dec - d0;
	CHECK(gout == 0 && dout < ENG_FPB && gout < gin && dout < din / 20 && model_now() == model); /* (decoded: its last block's rest, once) */
	printf("  a voice past its song's end: %u samples one at a time, %u frames decoded in 200 blocks (inside: %u, %u); the model the same %d\n",
	       gout, dout, gin, din, model);
	rev_hold(ENG_T2, true, true, 40); /* reversed there, at full speed: 4 bars, the first frames of them past the end */
	CHECK(E.slot[1].rev && !E.slot[1].half && v->dir < 0 && v->ra + 4 * 96000 > (int64_t)v->frames && E.nacks == 0);
	g0 = eng_prof_gen;
	d0 = eng_prof_dec;
	int nb = 0;

	for (; v->ipos > (int64_t)v->frames + 2 + 96 && nb < 2000; nb++) {
		step();
	}
	CHECK(nb > 20 && eng_prof_gen == g0 && eng_prof_dec == d0 && model_now() <= model);
	run(500); /* into the song */
	for (int i = 0; i < 2 * ENG_BLOCK; i++) {
		loud += out[i] != 0;
	}
	CHECK(loud > 0 && v->ipos < (int64_t)v->frames - 96 * 400 && !v->under);
	for (nb = 0; v->ipos <= (int64_t)v->frames && nb < 4000; nb++) { /* ... to the jump back past the end */
		step();
	}
	CHECK(nb > 3000 && nb < 4000 && v->dir < 0 && !v->under && E.underruns == 0 && E.nacks == 0);
	g0 = eng_prof_gen;
	run(10);
	CHECK(eng_prof_gen == g0 && v->ipos > (int64_t)v->frames && E.playing && E.underruns == 0);
}

/* Function + rwd: brake to a stop over 2 beats, release = tape start, the voices rejoin the
 * clock.
 */
/* No tape left over: speed 1, every voice attached, forward, on its timeline. */
static void tape_normal(const char *what)
{
	bool ok = !E.tape && E.tape_v == 1.0f;

	for (int n = 0; n < ENG_VOICES; n++) {
		const struct eng_voice *v = &E.voice[n];

		ok &= v->tl < 0 || (!v->det && v->dir == 1 && v->ipos == E.tl[v->tl].S);
	}
	if (!ok) {
		printf("  %s: tape state left over\n", what);
	}
	CHECK(ok);
}

static void test_brake(void)
{
	setup(1, 65536);
	play_from_start();
	run(1000);
	key(ENG_FN, true);
	step();
	brk_press();
	run(400);
	CHECK(E.tape_v > 0.0f && E.tape == 1); /* 2 beats: still slowing after 1.6 */
	run(200);
	CHECK(E.tape_v == 0.0f && E.voice[0].det && E.voice[0].ipos < E.tl[0].S);
	key(ENG_RWD, false);
	for (int b = 0; b < 400 && E.tape; b++) {
		step();
	}
	CHECK(!E.tape && !E.voice[0].det);
	for (int n = 0; n < 4; n++) {
		CHECK(E.voice[n].ipos == E.tl[0].S);
	}
	tape_normal("after a brake");
	key(ENG_FN, false);
	run(200);
	CHECK(E.underruns == 0 && P.bad == 0);
}

/* Function + fwd does nothing (echo out is gone): the same session with and without the press
 * is the same samples, no double flash, no brake; granular's window is not written. Run in a hot
 * cue set, which stands for the pad modes whose rocker is not their own (hot cues, loop rolls,
 * punch pads): in a chord set the rocker is the chords' (test_chord_rocker_first), in a granular
 * set fwd is the wash's.
 */
static void test_fwd_nothing(void)
{
	static int16_t o[2][300][ENG_BLOCK * 2];
	uint32_t nk[2];

	for (int r = 0; r < 2; r++) {
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		play_from_start();
		run(1000);
		key(ENG_FN, true);
		step();
		if (r) {
			key(ENG_FWD, true);
		}
		for (int b = 0; b < 300; b++) {
			step();
			memcpy(o[r][b], out, sizeof(out));
			if (b == 260 && r) {
				key(ENG_FWD, false);
			}
		}
		CHECK(!E.tape && E.tape_v == 1.0f && E.line.fill == 0);
		nk[r] = E.nacks;
		key(ENG_FN, false);
		run(10);
	}
	CHECK(memcmp(o[0], o[1], sizeof(o[0])) == 0 && nk[0] == nk[1]);
	CHECK(E.underruns == 0 && P.bad == 0);
}

/* Key routing for a dead vol key (set byte 95): the dead key does nothing; the live key's tap
 * is its own action (at the release), its hold the dead key's (from 250 ms), in every layer:
 * home volume, Track setup (half speed / reverse at the drop), the whole-mix triple tap (a
 * toggle), draw (vol+ out: taps are tap tempo, a hold the morph); stock is untouched.
 */
static void vr_press(int k, int ms)
{
	key(k, true);
	run(ms / 2);
	key(k, false);
	run(2);
}

static void test_vroute(void)
{
	for (int r = ENG_VR_NO_UP; r <= ENG_VR_NO_DN; r++) {
		int live = r == ENG_VR_NO_UP ? ENG_VDN : ENG_VUP, dead = ENG_VUP + ENG_VDN - live;
		int own = live == ENG_VUP ? 1 : -1; /* the live key's own volume step */

		setup(1, 65536);
		E.cfg.vroute = (uint8_t)r;
		play_from_start();
		run(100);
		E.mvol = 8;
		vr_press(dead, 600); /* the broken key: nothing */
		CHECK(E.mvol == 8 && !(E.keys & (1u << dead)));
		vr_press(live, 100); /* tap: its own step, at the release */
		CHECK(E.mvol == 8 + own);
		key(live, true);
		run(100); /* 200 ms: not decided yet, nothing sent */
		CHECK(E.mvol == 8 + own && !(E.keys & (1u << ENG_VUP | 1u << ENG_VDN)));
		run(300); /* held: the dead key's step from 250 ms (it repeats as that key does) */
		CHECK(E.keys == 1u << dead && (own > 0 ? E.mvol < 9 : E.mvol > 7));
		key(live, false);
		run(2);
		CHECK(!E.keys);
		/* draw: tap tempo (vol+) on taps, the morph (vol-) on a hold, whichever key lives */
		uint8_t m0 = E.lane[0].rec[11];

		key(ENG_FN, true);
		run(20);
		key(ENG_FN, false);
		run(20);
		key(ENG_FN, true);
		run(10);
		CHECK(E.draw.on);
		vr_press(live, 400);
		CHECK((E.lane[0].rec[11] >= 128) != (m0 >= 128));
		E.tap_bpm = 0;
		for (int i = 0; i < 4; i++) { /* 4 taps at 120 bpm: tap tempo takes them */
			vr_press(live, 60);
			run(250 - 32);
		}
		CHECK(E.lane[0].rec[11] == (m0 >= 128 ? 0 : 255)); /* the taps did not morph */
		CHECK(E.tap_bpm > 119u << 16 && E.tap_bpm < 121u << 16);
		key(ENG_FN, false);
		run(50);
	}
	/* stock: the vol keys as they are */
	setup(1, 65536);
	play_from_start();
	run(100);
	E.mvol = 8;
	vr_press(ENG_VUP, 60);
	vr_press(ENG_VDN, 60);
	vr_press(ENG_VDN, 60);
	CHECK(E.mvol == 7 && E.cfg.vroute == ENG_VR_STOCK);
	CHECK(E.underruns == 0 && P.bad == 0);
	printf("  key routing: vol+ out / vol- out, tap = the live key, hold = the dead key's; draw taps tap tempo\n");
}

/* The brake over the budget (its bus cost does not fit): refused with a
 * nack, nothing detaches; the release changes nothing; the voices stay on their timeline.
 */
/* The cycle model's total a frame, as the device's report and the refusal read-out count it. */
static int model_now(void)
{
	return eng_fx_cycles(&E) + ENG_CPU_FRAME * E.cfg.budget_pct / 100 - eng_fx_budget(&E);
}

/* Song 0 with its stems again at the song speed's steps `bits` names (header byte 199), over the
 * other songs' blocks: each the decoded stem through the player's Hermite at the step's ratio, as
 * the packers make them, then the table's block.
 */
/* song 0 with its stems again at the song speed steps in bits (header byte 199), from block at */
static void spd_tracks(uint8_t bits, uint32_t at)
{
	static int16_t pcm[ENG_FPB * 2];
	struct eng_song s;

	CHECK(eng_song_parse(img, LBA0, SLEN, &s) == 0);
	for (int k = 0; k < 6; k++) {
		for (int n = 0; bits >> k & 1u && n < 4; n++) {
			uint32_t q = eng_spd_q16[eng_spd_step[k] + 3], nb = eng_spd_blocks(&s, n, eng_spd_step[k]);
			uint8_t idx[2] = {0, 0};

			for (uint32_t j = 0; j < nb * ENG_FPB; j++) {
				uint64_t p = (uint64_t)j * q;
				int64_t i = (int64_t)(p >> 16);
				float u = (float)(p & 0xFFFF) / 65536.0f;

				for (int c = 0; c < 2; c++) {
					const int16_t *x = &ref[0][n][c];
					float x0 = x[2 * (i ? i - 1 : 0)], x1 = i < FRAMES ? x[2 * i] : 0.0f;
					float x2 = i + 1 < FRAMES ? x[2 * i + 2] : 0.0f, x3 = i + 2 < FRAMES ? x[2 * i + 4] : 0.0f;
					float cc = 0.5f * (x2 - x0), v = x1 - x2, w = cc + v, a = w + v + 0.5f * (x3 - x1);
					float y = ((a * u - (w + a)) * u + cc) * u + x1;

					pcm[2 * (j % ENG_FPB) + c] = (int16_t)(y > 32767.0f ? 32767 : y < -32768.0f ? -32768 : lrintf(y));
				}
				if (j % ENG_FPB == ENG_FPB - 1) {
					adpcm_encode(pcm, img + 512 * (size_t)(at + j / ENG_FPB), idx);
				}
			}
			at += nb;
		}
	}
	memset(img + 512 * (size_t)at, 0, 512);
	img[199] = bits;
	le32(img + 508, eng_crc32(img, 508));
	items[0].blocks = at + 1;
}

static void spd_song(uint8_t bits)
{
	make_songs();
	spd_tracks(bits, 1 + 4 * SBLK);
}

/* A step to a baked speed and back (Function + rwd, then fwd; the same song without the tracks
 * beside it, resampled as before): the tempo, the grid and the song's place are the resampled
 * run's in every block, the stems are read from the speed's tracks at x 1 (the model's cycles
 * those of x 1), their first blocks read ahead of the beat so that no block is silent and no
 * stem is cut, and what plays is the resampled run's sound.
 */
#define SPD_BLK 2300
static struct {
	uint32_t bpm;
	int64_t g0;
	double pos;
	float level;
	int cy;
	int8_t bstep;
	uint8_t dip;
} spd_tr[2][SPD_BLK];
static int16_t spd_out[2][SPD_BLK][ENG_BLOCK * 2];

static void spd_trace(int r, bool loop, bool cap)
{
	spd_song(r ? 0x04 : 0); /* step -1 */
	if (cap) {
		setup_cap(1);
	} else {
		setup(1, 65536);
	}
	E.cfg.pads = ENG_PAD_HCUE;
	E.cfg.fn_brake = false;
	P.lo = LBA0 + 1 + 4 * SBLK;
	P.hi = LBA0 + items[0].blocks;
	play_from_start();
	for (int b = 0; b < SPD_BLK; b++) {
		const struct eng_tl *t = &E.tl[0];

		if (loop && b == 100) {
			tap(ENG_PLAY);
			b += 2;
		}
		if (b == 500 || b == 1370) { /* (the second 46 blocks before a beat: time to read ahead) */
			key(ENG_FN, true);
			run(5);
			tap(b == 500 ? ENG_RWD : ENG_FWD);
			key(ENG_FN, false);
			b += 7;
		}
		step();
		spd_tr[r][b].bpm = E.bpm;
		spd_tr[r][b].g0 = E.g0_q;
		spd_tr[r][b].bstep = t->bstep;
		spd_tr[r][b].dip = E.spd_dip;
		spd_tr[r][b].pos = ((double)t->S + t->sfrac / 4294967296.0) * eng_spd_q16[t->bstep + 3] / 65536.0;
		spd_tr[r][b].cy = model_now();
		CHECK(!t->bstep || (E.voice[E.slot[0].va].frac == 0 && t->inc_q == (uint64_t)1 << 32)); /* whole frames: no interpolation */
		spd_tr[r][b].level = 0.0f; /* what moves in the block: none in a silent one or one that holds a sample */
		for (int i = 2; i < 2 * ENG_BLOCK; i++) {
			spd_tr[r][b].level += (float)(out[i] - out[i - 2]) * (out[i] - out[i - 2]);
		}
		memcpy(spd_out[r][b], out, sizeof(out));
	}
	CHECK(E.loop_on == loop && E.underruns == 0 && E.spd_i == 0 && E.tl[0].bstep == 0 && (P.hits > 0) == (r == 1));
}

/* Steps down two speeds and back over baked tracks: a track plays whole frames, so a voice drops
 * the part of a frame its place has there; the timeline keeps it and the voices take their place
 * from it at every turn, so back at x 1 they are where the resampled run's are, to the frame's
 * part (taken from their own place they fell a frame's part behind at each turn).
 */
static void test_speed_baked_place(void)
{
	int64_t S[2];
	uint32_t fr[2];

	for (int r = 0; r < 2; r++) {
		spd_song(r ? 0x06 : 0); /* steps -2 and -1 */
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		for (int b = 0; b < 3000; b++) {
			if (b == 300 || b == 1000 || b == 1700 || b == 2300) {
				key(ENG_FN, true);
				run(5);
				tap(b < 1500 ? ENG_RWD : ENG_FWD);
				key(ENG_FN, false);
			}
			step();
		}
		const struct eng_voice *v = &E.voice[E.slot[0].va];

		CHECK(E.spd_i == 0 && E.tl[0].bstep == 0 && E.underruns == 0 && E.nacks == 0);
		CHECK(v->ipos == E.tl[0].S && v->frac == E.tl[0].sfrac);
		S[r] = E.tl[0].S;
		fr[r] = E.tl[0].sfrac;
	}
	CHECK(S[0] == S[1] && fr[0] != 0 && abs((int32_t)(fr[0] - fr[1])) < 16); /* (2^-32 frames: the mapping's rounding) */
}

/* A tap too close to its beat for the stems' blocks (a read every 4 audio blocks, 9 blocks before the beat) makes the step
 * wait a beat: the reversed slot is not cut for the wait, only the block before the beat the step
 * lands on (cut a block before the first beat, it stayed silent for the whole beat of the wait).
 */
static void test_speed_baked_rev_wait(void)
{
	int turned = -1, cut = 0;

	spd_song(0x04);
	setup(3, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	E.cfg.fn_brake = false;
	play_from_start();
	run(1300); /* (a bar in: the slot can be reversed) */
	key(ENG_T2, true);
	run(5);
	tap(ENG_FWD);
	key(ENG_T2, false);
	run(400);
	CHECK(E.slot[1].rev && !E.slot[0].rev);
	for (int i = 0; i < 2000; i++) { /* to 15 blocks before a beat: the tap is down 6 on */
		int64_t ph = (((int64_t)E.M << 32) - E.g0_q) % (int64_t)E.beat_q;

		if ((((int64_t)E.beat_q - (ph < 0 ? ph + (int64_t)E.beat_q : ph)) >> 32) / ENG_BLOCK == 15) {
			break;
		}
		step();
	}
	key(ENG_FN, true);
	run(5);
	key(ENG_RWD, true);
	for (int b = 0; b < 900; b++) {
		step();
		if (b == 2) {
			key(ENG_RWD, false);
			key(ENG_FN, false);
		}
		turned = turned < 0 && E.tl[0].bstep == -1 ? b : turned;
		cut += turned < 0 && E.spd_dip;
	}
	CHECK(turned > 200 && cut <= 2 && !E.spd_dip && E.slot[1].mute.tgt == 1.0f); /* waited a beat; cut a block */
	CHECK(E.underruns == 0 && E.nacks == 0);
	make_songs();
}

/* A speed step with a short Play loop on: the stems' place on the beat is inside the loop (a
 * beat on the loop's start is taken from before its end: the place was put before the loop, its
 * blocks never read, and the step never landed), and the blocks read ahead go on through the
 * loop's end to its start, as the voices will (read straight on past the end, a loop that
 * wraps within them underran at the turn). Loops of 1/4 and 1/8 beat, a read every block and
 * every 4: the step lands within two beats, no underrun, no silent block, the loop still on.
 */
static void test_speed_baked_loop(void)
{
	for (int k = 0; k < 4; k++) {
		int turned = -1, silent = 0;

		spd_song(0x08);
		setup(k & 1 ? 3 : 0, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(300);
		tap(ENG_PLAY);
		for (int i = 0; i < 2 + k / 2; i++) {
			run(20);
			tap(ENG_RWD);
		}
		run(430 + 60 * k);
		key(ENG_FN, true);
		run(5);
		key(ENG_FWD, true);
		for (int b = 0; b < 800; b++) {
			float lv = 0.0f;

			step();
			if (b == 2) {
				key(ENG_FWD, false);
				key(ENG_FN, false);
			}
			turned = turned < 0 && E.tl[0].bstep == 1 ? b : turned;
			for (int i = 2; i < 2 * ENG_BLOCK; i++) {
				lv += (float)(out[i] - out[i - 2]) * (float)(out[i] - out[i - 2]);
			}
			silent += lv == 0.0f;
		}
		CHECK(turned >= 0 && turned < 520 && silent == 0 && E.loop_on && E.loop_e == -2 - k / 2);
		CHECK(E.underruns == 0 && E.nacks == 0 && !E.spd_dip);
	}
	make_songs();
}

/* Play held and the rocker tapped: the loop moves by its length, and the stems go on with no gap:
 * where it goes is read ahead and the move waits for it, 8 ms at a time (it jumped at once to
 * blocks not read: 7 taps of 10 underran on every slot). Taps at 20 places in the beat, fwd and
 * rwd, a read every block and every 4: every tap moves the loop, no underrun, no voice silent.
 */
static void test_loop_move_read(void)
{
	for (int k = 0; k < 40; k++) {
		int quiet = 0, moves = 0;

		make_songs();
		setup(k & 1 ? 3 : 0, 65536);
		play_from_start();
		run(900 + 13 * (k / 2));
		key(ENG_PLAY, true);
		run(300);
		CHECK(E.loop_on && E.tl[0].lp);
		for (int i = 0; i < 4; i++) {
			int64_t la = E.tl[0].la;

			key(i < 2 ? ENG_FWD : ENG_RWD, true);
			for (int b = 0; b < 300 + 7 * (k / 2); b++) {
				step();
				if (b == 3) {
					key(i < 2 ? ENG_FWD : ENG_RWD, false);
				}
				for (int n = 0; n < 4; n++) {
					quiet += E.voice[E.slot[n].va].under || E.voice[E.slot[n].va].uf < 1.0f;
				}
			}
			moves += E.tl[0].la == la + (i < 2 ? 1 : -1) * (E.tl[0].lz - E.tl[0].la);
		}
		key(ENG_PLAY, false);
		run(50);
		CHECK(moves == 4 && quiet == 0 && E.underruns == 0 && E.nacks == 0 && E.npend == 0);
	}
}

/* A slot at half speed keeps playing through a speed step: it is off the timeline, but its
 * place on the beat is known (where it is, on at half the song's rate), so its new track is
 * read ahead as the others' are (it was cut for the turn and silent until its ring was full
 * again: 20 ms with a read every block, 60 at every 4, 150 at every 8). A read every block,
 * every 4 and every 8: the step lands, the slot is never cut, its voice never silent.
 */
static void test_speed_baked_half(void)
{
	for (int lat = 0; lat < 8; lat += lat ? 4 : 3) {
		int turned = -1, quiet = 0;

		spd_song(0x04);
		setup(lat, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(300);
		key(ENG_T2, true);
		run(5);
		tap(ENG_RWD);
		key(ENG_T2, false);
		run(450);
		CHECK(E.slot[1].half && !E.slot[1].rev);
		key(ENG_FN, true);
		run(5);
		key(ENG_RWD, true);
		for (int b = 0; b < 900; b++) {
			const struct eng_voice *v = &E.voice[E.slot[1].va];

			step();
			if (b == 2) {
				key(ENG_RWD, false);
				key(ENG_FN, false);
			}
			turned = turned < 0 && E.tl[0].bstep == -1 ? b : turned;
			quiet += E.spd_dip || v->under || v->uf < 1.0f || E.slot[1].mute.v < 1.0f;
		}
		CHECK(turned >= 0 && quiet == 0 && E.slot[1].half);
		CHECK(E.underruns == 0 && E.nacks == 0);
	}
	make_songs();
}

/* A reversed slot too, and one reversed at half speed: its place on the beat is where it is, back
 * the way it goes (it was cut for the turn until its ring was full on the new track: 20 ms with a
 * read every block, 100 at every 4, 470 at every 8, and reversed at half speed at every 8 it
 * stayed cut for seconds). The step tapped 0.2, 0.4 and 1.6 s after the slot was reversed.
 */
static void test_speed_baked_rev(void)
{
	for (int k = 0; k < 18; k++) {
		int lat = k % 3 ? 4 * (k % 3) - 1 : 0, turned = -1, quiet = 0;
		bool half = k >= 9;

		spd_song(0x08);
		setup(lat, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(1500);
		key(ENG_T2, true);
		run(5);
		tap(ENG_FWD);
		if (half) {
			tap(ENG_RWD);
		}
		key(ENG_T2, false);
		run(100 << (k / 3 % 3) * 3 / 2); /* 100, 200, 800 blocks */
		CHECK(E.slot[1].rev && E.slot[1].half == half);
		uint32_t und = E.underruns; /* (the reversal's own, at a read every 8 with the Track let go at once) */

		key(ENG_FN, true);
		run(5);
		key(ENG_FWD, true);
		for (int b = 0; b < 900; b++) {
			const struct eng_voice *v = &E.voice[E.slot[1].va];

			step();
			if (b == 2) {
				key(ENG_FWD, false);
				key(ENG_FN, false);
			}
			turned = turned < 0 && E.tl[0].bstep == 1 ? b : turned;
			quiet += E.spd_dip || v->under || v->uf < 1.0f || E.slot[1].mute.v < 1.0f;
		}
		CHECK(turned >= 0 && quiet == 0 && E.slot[1].rev && E.voice[E.slot[1].va].dir < 0);
		CHECK(E.underruns == und && E.nacks == 0);
	}
	make_songs();
}

/* The slot turned around between the step's tap and its beat (reversed then, or back to forward):
 * its place on the beat is not where it was read ahead. The step lands all the same, and the slot
 * plays again once its ring is full where it is; how long it is silent is printed, not bounded.
 */
static void test_speed_baked_rev_turn(void)
{
	int worst = 0;

	for (int k = 0; k < 12; k++) {
		int lat = k % 3 ? 4 * (k % 3) - 1 : 0, turned = -1, quiet = 0, at = k / 6 ? 40 : 10;
		bool rev = k / 3 & 1;

		spd_song(0x08);
		setup(lat, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(1500);
		if (rev) {
			key(ENG_T2, true);
			run(20);
			tap(ENG_FWD);
			key(ENG_T2, false);
			run(300);
		}
		uint32_t und = E.underruns;

		key(ENG_FN, true);
		run(5);
		key(ENG_FWD, true);
		for (int b = 0; b < 1200; b++) {
			const struct eng_voice *v = &E.voice[E.slot[1].va];

			step();
			if (b == 2) {
				key(ENG_FWD, false);
				key(ENG_FN, false);
			}
			if (b == at || b == at + 30) {
				key(ENG_T2, b == at);
			}
			if (b == at + 20 || b == at + 24) {
				key(ENG_FWD, b == at + 20);
			}
			turned = turned < 0 && E.tl[0].bstep == 1 ? b : turned;
			quiet += E.spd_dip || v->under || v->uf < 1.0f || E.slot[1].mute.v < 1.0f;
		}
		const struct eng_voice *v = &E.voice[E.slot[1].va];

		CHECK(turned >= 0 && E.slot[1].rev == !rev && !E.spd_dip && !v->under && v->uf == 1.0f && E.slot[1].mute.v == 1.0f);
		CHECK(E.nacks == 0 && E.underruns <= und + 2 && quiet < 300);
		worst = quiet > worst ? quiet : worst;
	}
	printf("  a slot turned around between a speed step's tap and its beat: silent %d ms at most\n", 2 * worst);
	make_songs();
}

/* A step tapped in the song's last seconds: the new track's blocks are read ahead from where the
 * song will be, and the track ends there: nothing past its last block is read (the 8 blocks read
 * ahead went on past it, into the next track; from the song's last track, past the song: on a
 * card a refused read).
 */
static void test_speed_baked_end(void)
{
	spd_song(0x04);
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	E.cfg.fn_brake = false;
	P.lo = LBA0 + items[0].blocks - 1; /* the block after the last track's last, and on */
	P.hi = P.lo + 64;
	play_from_start();
	run(SECS * 500 - 220); /* 0.44 s before the end: the step lands on the song's last beat, its end */
	CHECK(E.playing && P.hits == 0);
	key(ENG_FN, true);
	run(5);
	tap(ENG_RWD);
	key(ENG_FN, false);
	run(600);
	CHECK(E.spd_i == -1 && E.tl[0].bstep == -1 && P.hits == 0 && P.bad == 0 && E.spd_forced == 0);
	make_songs();
}

/* Function + rwd: a press under 500 ms is the song speed's step at its release, held to 500 ms it
 * is the brake and no step; no press does nothing (250 .. 499 ms was the brake before, 250 ms
 * nothing). The Play row under Function: the speed on its floor (a step down: Play 1 dark; a step
 * up: Play 4 at half, the others dim), the beat's dot on top; the same for 1 s from the landing
 * with Function let go; the brake: the four alike, at the tape's rate.
 */
static bool spd_row(int step) /* the Play row's floor is that step's (the beat's dot, where it is, aside) */
{
	int ok = 0;

	for (int i = 0; i < 4; i++) {
		uint16_t v = E.led[4 + i];

		ok += v == 1023 || (i < -step ? v == 0 : i >= 4 - step ? v >= 200 : v > 0 && v < 200);
	}
	return ok == 4;
}

static void test_speed_tap_window(void)
{
	static const int ms[] = {60, 248, 300, 499, 500, 600};
	for (unsigned i = 0; i < sizeof(ms) / sizeof(ms[0]); i++) {
		bool brake = ms[i] >= 500;

		spd_song(0x0C);
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = true;
		play_from_start();
		run(1000);
		key(ENG_FN, true);
		run(5);
		CHECK(spd_row(0)); /* x 1: the row as it was, dim */
		key(ENG_RWD, true);
		run(ms[i] / 2);
		CHECK((E.tape != 0) == brake);
		key(ENG_RWD, false);
		run(1);
		CHECK((E.tape != 0) == brake && E.spd_i == (brake ? 0 : -1) && E.nacks == 0);
		if (brake) {
			key(ENG_RWD, true); /* held on: the row is the tape's rate */
			run(400);
			CHECK(E.tape != 0 && E.tape_v < 0.9f && E.led[4] < 1023 && E.led[4] == E.led[5] && E.led[5] == E.led[6] &&
			      E.led[6] == E.led[7]);
			key(ENG_RWD, false);
		} else {
			run(25); /* (past the flash) */
			for (int n = 0; n < 600 && E.led[4] == 1023; n++) {
				run(1); /* (the dot off Play 1) */
			}
			CHECK(spd_row(-1) && E.led[4] == 0); /* a step down: Play 1 dark */
			key(ENG_FN, false);
			for (int n = 0; n < 2000 && E.tl[0].bstep != -1; n++) {
				run(1);
			}
			run(60); /* (past the landing's flash) */
			CHECK(E.tl[0].bstep == -1 && E.spd_show && spd_row(-1));
			run(500);
			CHECK(!E.spd_show);
		}
		key(ENG_FN, false);
		run(700);
		CHECK(E.tape == 0 && E.underruns == 0);
	}
	spd_song(0x0C); /* a step up: Play 4 at half, over the dim ones */
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	play_from_start();
	run(1000);
	key(ENG_FN, true);
	run(5);
	key(ENG_FWD, true);
	run(200); /* 400 ms: a tap */
	key(ENG_FWD, false);
	run(1);
	run(25);
	for (int n = 0; n < 600 && E.led[7] == 1023; n++) {
		run(1);
	}
	CHECK(E.spd_i == 1 && spd_row(1) && E.led[7] < 1023);
	key(ENG_FN, false);
	run(300);
	make_songs();
}

/* The net: a step whose tracks are still not read after 4 beats lands on that beat all the same,
 * the stem that is not ready cut as a reversed slot was (a block's ramp before the beat, back when
 * its ring is full), counted (spd_forced; on the device's console line). Here slot 2's blocks on
 * the new track are thrown out of its cache as they arrive. No underrun, the other slots not cut.
 */
static void test_speed_baked_net(void)
{
	int turned = -1, cut1 = 0, others = 0;
	uint32_t own;

	spd_song(0x04);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	E.cfg.fn_brake = false;
	play_from_start();
	run(300);
	own = E.tl[0].song.stem[1].blocks;
	key(ENG_FN, true);
	run(5);
	key(ENG_RWD, true);
	for (int b = 0; b < 1500; b++) {
		struct eng_voice *v = &E.voice[E.slot[1].va];

		for (int i = 0; turned < 0 && i < v->ncache; i++) {
			v->st[i] = v->tag[i] >= (int32_t)own && v->st[i] == 2 ? 0 : v->st[i];
		}
		step();
		if (b == 2) {
			key(ENG_RWD, false);
			key(ENG_FN, false);
		}
		turned = turned < 0 && E.tl[0].bstep == -1 ? b : turned;
		cut1 += (E.spd_dip >> 1 & 1u) != 0;
		others += (E.spd_dip & ~2u) != 0;
	}
	int beat = (int)(E.beat_q >> 32) / ENG_BLOCK;

	CHECK(turned > 3 * beat && turned <= 4 * beat + 8 && E.spd_forced == 1 && cut1 > 0 && cut1 < 60 && others == 0);
	CHECK(!E.spd_dip && E.slot[1].mute.v == 1.0f && E.underruns == 0 && E.nacks == 0);
	forced_meant += E.spd_forced;
	make_songs();
}

/* A speed step lands whatever the slots hold. A song of fewer than four stems has voices with no
 * track on its empty slots: they have nothing to read ahead and nothing to wait for (the step
 * waited for their blocks, which are never read: it never landed, with no refusal). The same for
 * a slot cut by its Track key, a slot held in its setup, and a step tapped in the song's last
 * beats. Each: the step lands within 3 beats, no slot is left cut, no underrun.
 */
static int spd_lands(bool setup)
{
	int turned = -1;

	key(ENG_FN, true);
	run(5);
	key(ENG_RWD, true);
	for (int b = 0; b < 800; b++) {
		step();
		if (b == 2) {
			key(ENG_RWD, false);
			key(ENG_FN, false);
		}
		if (setup && (b == 5 || b == 10 || b == 14)) { /* Track 2 held and fwd tapped: its setup, held on */
			key(b == 5 ? ENG_T2 : ENG_FWD, b != 14);
		}
		turned = turned < 0 && E.tl[0].bstep == -1 ? b : turned;
	}
	return turned;
}

static void spd_few(int stems, bool mono)
{
	make_songs();
	for (int n = stems; n < 4; n++) {
		le32(img + 48 + 16 * n + 4, 0);
	}
	img[197] = mono ? 1 : 0;
	le32(img + 508, eng_crc32(img, 508));
	spd_tracks(0x04, 1 + (uint32_t)stems * SBLK);
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	E.cfg.fn_brake = false;
	play_from_start();
	run(300);
}

static void test_speed_baked_lands(void)
{
	for (int k = 0; k < 4; k++) { /* 1, 2, 3 stems; one stem stored mono */
		spd_few(k < 3 ? k + 1 : 1, k == 3);
		CHECK(E.tl[0].song.spd == 0x04 && E.tl[0].song.stem[k < 3 ? k + 1 : 1].blocks == 0);
		int at = spd_lands(false);

		CHECK(at >= 0 && at < 760 && !E.spd_dip && E.underruns == 0 && E.nacks == 0);
		for (int n = 0; n < 4; n++) {
			CHECK(E.slot[n].mute.tgt == 1.0f && !E.slot[n].cut);
		}
		CHECK(E.voice[E.slot[0].va].lba != E.tl[0].song.stem[0].lba && !E.voice[E.slot[0].va].under);
	}
	for (int k = 0; k < 3; k++) { /* a slot cut; a slot held in its setup; the song's last beats */
		spd_song(0x04);
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(300);
		if (k == 0) {
			tap(ENG_T2);
			run(100);
			CHECK(E.slot[1].cut);
		} else if (k == 2) {
			run_to((int64_t)E.tl[0].song.frames - 3 * 24000);
		}
		int at = spd_lands(k == 1);

		CHECK(at >= 0 && at < 760 && E.nacks == 0 && (k != 1 || E.slot[1].setup));
		if (k == 1) {
			key(ENG_T2, false);
			run(300);
		}
		CHECK(!E.spd_dip && (k == 2 || E.underruns == 0));
	}
	make_songs();
}

static void test_speed_baked(void)
{
	for (int loop = 0; loop < 2; loop++) {
		int gap = 0, turned = 0, land = 0, dips = 0;
		double off = 0.0, e2 = 0.0, s2 = 0.0;

		spd_trace(0, loop, false);
		CHECK(E.nacks == 0);
		spd_trace(1, loop, false);
		CHECK(E.nacks == 0);
		for (int b = 0; b < SPD_BLK; b++) {
			const __typeof__(spd_tr[0][0]) *a = &spd_tr[0][b], *k = &spd_tr[1][b];
			double d = fabs(a->pos - k->pos);

			CHECK(a->bpm == k->bpm && a->g0 == k->g0 && a->bstep == 0);
			off = d > off ? d : off;
			turned += k->bstep == -1;
			land = land || k->bstep != -1 ? land : b;
			gap += a->level > 0.0f && k->level == 0.0f;
			dips += k->dip;
		}
		/* in place: a frame's fraction off at most (a loop's ends are whole frames of the track read) */
		CHECK(turned > 600 && off < (loop ? 2.0 : 1e-6));
		CHECK(gap == 0 && !dips); /* read ahead of the beat: no silent or held block, no cut */
		/* the sound, once the rings are full: the resampled run's, the tracks' second coding apart */
		for (int b = land + 60; b < land + 560; b++) {
			for (int i = 0; i < 2 * ENG_BLOCK; i++) {
				double d = spd_out[0][b][i] - spd_out[1][b][i];

				e2 += d * d;
				s2 += (double)spd_out[0][b][i] * spd_out[0][b][i];
			}
		}
		CHECK(s2 > 0.0 && e2 < 0.01 * s2);
		for (int b = 2000; !loop && b < SPD_BLK; b++) { /* and back at x 1: the same samples */
			for (int i = 0; i < 2 * ENG_BLOCK; i++) {
				CHECK(abs(spd_out[0][b][i] - spd_out[1][b][i]) <= 1);
			}
		}
	}
	/* the measured table: four stems resampled at x 0.75 are over the cap and the step is refused;
	 * with the tracks it is taken, and costs what x 1 does (less while the stems are cut)
	 */
	spd_trace(0, false, true);
	CHECK(E.nacks > 0 && E.nk.why == ENG_NK_CPU && spd_tr[0][1000].bpm == spd_tr[0][400].bpm);
	spd_trace(1, false, true);
	CHECK(E.nacks == 0 && spd_tr[1][1000].bstep == -1 && spd_tr[1][1000].cy == spd_tr[1][400].cy);
	for (int b = 500; b < 1400; b++) {
		CHECK(spd_tr[1][b].cy <= spd_tr[1][400].cy);
	}
	make_songs();
}

/* On a baked speed's tracks a slot's half speed and reverse and the brake are what they are at
 * x 1 (the track read slower, backward, braked): nothing refused, no underrun, the tracks stay,
 * and the voices come back to the timeline's frame. A step taken while stopped turns at once,
 * and the song plays the tracks from its start.
 */
static void spd_tap(int k)
{
	key(ENG_FN, true);
	run(5);
	tap(k);
	key(ENG_FN, false);
}

static void test_speed_baked_play(void)
{
	spd_song(0x04);
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	spd_tap(ENG_RWD); /* stopped: at once */
	CHECK(E.spd_i == -1 && E.tl[0].bstep == -1 && E.tl[0].inc_q == (uint64_t)1 << 32 && E.nacks == 0);
	play_from_start();
	run(1100); /* (the slot is reversed below a bar or more in: a bar is 2.67 s at this speed) */
	CHECK(E.tl[0].S == E.M && E.voice[E.slot[0].va].ipos == E.M && E.underruns == 0 && P.bad == 0);
	key(ENG_T2, true);
	run(5);
	tap(ENG_RWD);
	key(ENG_T2, false);
	run(600);
	CHECK(E.slot[1].half && E.tl[0].bstep == -1 && E.nacks == 0 && E.underruns == 0);
	key(ENG_T2, true);
	run(5);
	tap(ENG_RWD);
	tap(ENG_FWD);
	key(ENG_T2, false);
	run(600);
	CHECK(!E.slot[1].half && E.slot[1].rev && E.voice[E.slot[1].va].dir == -1 && E.nacks == 0 && E.underruns == 0);
	key(ENG_FN, true);
	step();
	brk_press();
	run(900); /* (2 beats, a third longer at this speed) */
	CHECK(E.tape_v == 0.0f && E.voice[E.slot[0].va].det);
	key(ENG_RWD, false);
	for (int b = 0; b < 400 && E.tape; b++) {
		step();
	}
	key(ENG_FN, false);
	run(200);
	CHECK(!E.tape && E.tl[0].bstep == -1 && E.voice[E.slot[0].va].ipos == E.tl[0].S && E.voice[E.slot[0].va].frac == 0);
	spd_tap(ENG_FWD);
	run(700);
	CHECK(E.spd_i == 0 && E.tl[0].bstep == 0 && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
	make_songs();
}

static void test_brake_refused(void)
{
	struct eng_cfg c;

	eng_cfg_default(&c);
	c.cost[ENG_CY_BTAPE] = 1333;
	c.rd_req_us = c.rd_blk_us = 0;
	c.capacity = 1300;
	setup_cfg(1, &c);
	play_from_start();
	run(1000);
	for (int i = 0; i < 1; i++) {
		int k = ENG_RWD;
		uint32_t nk = E.nacks;

		key(ENG_FN, true);
		step();
		brk_press();
		run(100);
		CHECK(!E.tape && E.nacks == nk + 1 && E.tape_v == 1.0f);
		/* the read-out: the cap's rule, the model with the brake on top */
		CHECK(E.nk.why == ENG_NK_CPU && E.nk.ask == model_now() + 1333 && E.nk.line && !E.nk.wash);
		key(k, false);
		run(50);
		key(ENG_FN, false);
		run(50);
		tape_normal("brake refused");
	}
	CHECK(E.underruns == 0 && P.bad == 0);
	printf("  brake: admitted (ENG_CY_BTAPE), refused over the budget\n");
}

/* The refusal read-out (struct eng_nk) names the rule: the app's own, an empty hot cue, a jam
 * with no pool. (The cap's numbers: test_fx_admission, test_brake_refused; the range: the speed
 * steps; a wash move: the baked wash's refusals.)
 */
static void test_nack_why(void)
{
	setup(1, 65536);
	CHECK(E.nk.why == ENG_NK_NONE && !E.nk.line);
	eng_nack(&E);
	CHECK(E.nk.why == ENG_NK_APP && E.nk.line && E.nacks == 1);
	E.cfg.pads = ENG_PAD_HCUE;
	play_from_start();
	run(100);
	key(ENG_FN, true);
	step();
	tap(ENG_T1); /* the song has no hot cue */
	run(50);
	CHECK(E.nk.why == ENG_NK_EMPTY && E.nacks == 2);
	key(ENG_FN, false);
	run(10);
	eng_jam_arm(&E); /* no pool */
	CHECK(E.nk.why == ENG_NK_FULL && !E.nk.ask && !E.nk.wash && E.nacks == 3);
	printf("  refusal read-out: the rule (app, empty, full), the cap's numbers, the wash's move\n");
}

/* Snap: a press 29 ms after a 1/16 point fires at once anchored to it, 31 ms waits; at
 * 180 BPM the 1/32T late window is half a step (666 frames).
 */
static void test_late_window(void)
{
	for (int late = 1392; late <= 1488; late += 96) {
		setup(1, 65536);
		play_from_start();
		run_to(18000 + late);
		key(ENG_PLAY, true);
		step();
		if (late == 1392) {
			CHECK(E.loop_on && E.npend == 0 && E.tl[0].la == 18000);
		} else {
			CHECK(!E.loop_on && E.npend == 1);
			while (!E.loop_on) {
				step();
			}
			CHECK(E.tl[0].la == 24000 && E.M - 24000 <= ENG_BLOCK);
		}
		key(ENG_PLAY, false);
	}
	for (int k = 0; k < 2; k++) {
		struct eng_cfg c;

		eng_cfg_default(&c);
		c.speed_q16 = 98304; /* 180 BPM */
		c.snap_grid = ENG_G32T;
		setup_cfg(1, &c);
		play_from_start();
		run(200);
		uint64_t st = E.beat_q / 12;

		CHECK(st >> 33 == 666);
		for (;;) {
			int64_t kk = (int64_t)(((uint64_t)E.M << 32) / st);
			int64_t d = E.M - (int64_t)((kk * st) >> 32);

			if (k == 0 ? (d >= 600 && d <= 666) : (d >= 667 && d <= 760)) {
				break;
			}
			step();
		}
		key(ENG_PLAY, true);
		step();
		CHECK(k == 0 ? E.loop_on && E.npend == 0 : !E.loop_on && E.npend == 1);
		key(ENG_PLAY, false);
	}
}

/* Loop starts pressed at random times land on the 1/16 grid, fired in the block holding the
 * point (late window: the point before the press).
 */
static void test_random_loops(void)
{
	uint32_t x = 777;
	int bad = 0;

	setup(1, 65536);
	play_from_start();
	for (int r = 0; r < 200; r++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		if (E.M > 20 * ENG_RATE) { /* stay inside the song */
			setup(1, 65536);
			play_from_start();
		}
		run(20 + (int)(x % 97));
		int64_t press = E.M;

		key(ENG_PLAY, true);
		int64_t m0 = E.M;

		step();
		for (int g = 0; g < 200 && !E.loop_on; g++) {
			m0 = E.M;
			step();
		}
		if (!E.loop_on) {
			printf("loop r=%d press=%lld npend=%d ctx=%d keys=%x latch=%d\n", r, (long long)press,
			       E.npend, E.ctx, E.keys, E.loop_latch);
			bad++;
			break;
		}
		int64_t la = E.tl[0].la;

		bad += la % 6000 != 0;
		bad += la > press ? !(la >= m0 && la < E.M) : press - la > 1440;
		run(130);
		key(ENG_PLAY, false); /* a hold: momentary */
		step();
		bad += E.loop_on;
	}
	CHECK(bad == 0);
	CHECK(E.underruns == 0);
}

/* Random context / fader traces at home: once the first move's glide ends the value is the
 * position, and no per-sample step outside a grid-timed glide exceeds 1 %.
 */
static void test_fader_traces(void)
{
	static const int ctxkey[5] = {-1, ENG_FN, ENG_FWD, ENG_PLAY, ENG_T3};
	uint32_t x = 4242;
	int big = 0, off = 0, rounds = 0;

	setup(1, 65536);
	play_from_start();
	for (int tr = 0; tr < 10000; tr++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		int k = ctxkey[x % 5], len = 1 + (int)(x >> 8 & 31);
		bool frozen = k == ENG_PLAY || k == ENG_T3;

		if (k >= 0) {
			key(k, true);
		}
		for (int b = 0; b < len; b++) {
			if (!frozen && b % 4 == 0) {
				int n = (int)(x >> (b & 15) & 3);

				fader(n, (int)((x >> 3) % 1024));
			}
			step();
		}
		if (k >= 0) {
			key(k, false);
			if (k == ENG_PLAY) {
				tap(ENG_PLAY); /* a latched loop: release it */
			}
		}
		for (int b = 0; b < 120; b++) { /* home: moves every 8 ms, up to 300 counts */
			if (b % 4 == 0 && b < 60) {
				int n = (int)(x >> (b & 7) & 3), v = (int)E.fpos[n] + (int)((x >> b % 13) % 601) - 300;

				fader(n, v < 0 ? 0 : v > 1023 ? 1023 : v);
			}
			step();
			for (int n = 0; n < 4; n++) {
				const struct eng_slot *s = &E.slot[n];
				bool gl = s->glide && E.T < s->glide_end;
				float d = s->vol.left ? s->vol.dv : 0.0f;

				big += !gl && (d > 0.01f || d < -0.01f);
			}
		}
		for (int n = 0; n < 4; n++) {
			const struct eng_slot *s = &E.slot[n];

			if (!s->wait && !s->vol.left) {
				off += s->vol.v != (float)E.fpos[n] / 1023.0f;
				rounds++;
			}
		}
	}
	CHECK(big == 0 && off == 0 && rounds > 10000);
	printf("  fader traces: 10000, %d settled values checked\n", rounds);
}

/* Same events -> the same samples: songs, cue, take all, swaps, mix-in faders, brake,
 * nudge, loops.
 */
static uint32_t script_mix(void)
{
	uint32_t hsh = 2166136261u, x = 99;

	setup(2, 65536);
	for (int b = 0; b < 12000; b++) {
		static const struct {
			int at, k, dn;
		} ev[] = {
			{20, ENG_PLAY, 1}, {21, ENG_PLAY, 0}, {402, ENG_FWD, 1},
			{405, ENG_FWD, 0}, {700, ENG_FWD, 1}, {720, ENG_T2, 1},
			{722, ENG_T2, 0}, {900, ENG_PLAY, 1}, {902, ENG_PLAY, 0}, {950, ENG_FWD, 0},
			{3000, ENG_FN, 1}, {3010, ENG_RWD, 1}, {3200, ENG_RWD, 0}, {3500, ENG_FN, 0},
			{4000, ENG_FWD, 1}, {4005, ENG_FWD, 0}, {5000, ENG_PLAY, 1}, {5300, ENG_PLAY, 0},
			{6000, ENG_RWD, 1}, {9000, ENG_RWD, 0}, {9500, ENG_FN, 1}, {9510, ENG_FWD, 1},
			{9600, ENG_FWD, 0}, {9700, ENG_FN, 0},
		};
		for (size_t i = 0; i < sizeof(ev) / sizeof(ev[0]); i++) {
			if (ev[i].at == b) {
				key(ev[i].k, ev[i].dn);
			}
		}
		if (b == 10) {
			faders(800, 300, 1023, 10);
		}
		if (b > 6000 && b < 9000 && b % 4 == 0) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			fader((int)(x & 3), (int)(x >> 8) % 1024);
		}
		step();
		for (int i = 0; i < ENG_BLOCK * 2; i++) {
			hsh = (hsh ^ (uint16_t)out[i]) * 16777619u;
		}
	}
	return hsh;
}

static void test_determinism_mix(void)
{
	uint32_t a = script_mix(), b = script_mix();

	CHECK(a == b && E.switches > 0);
	printf("  determinism (transitions): %08x\n", a);
}

/* Host CPU per block: 8 voices (4 slots parked mid-crossfade). */
/* ---- phase 4: effects, flavor macros ---- */

static uint32_t hash_out(uint32_t h)
{
	for (int i = 0; i < ENG_BLOCK * 2; i++) {
		h = (h ^ (uint16_t)out[i]) * 16777619u;
	}
	return h;
}

static bool near(float a, float b)
{
	return fabsf(a - b) < 2e-3f;
}

/* Function held, fader n to v; waits out the layer glide. */
static void macro_to(int n, int v)
{
	fader(n, v);
	run(100);
}

/* A macro in its bottom zone is the dry slot, bit for bit; after an excursion and back, too. */
static void test_fx_bottom(void)
{
	uint32_t ha = 2166136261u, hb = ha, hx = ha, hd = ha;

	setup(0, 65536);
	play_from_start();
	for (int b = 0; b < 600; b++) {
		step();
		ha = b >= 400 ? hash_out(ha) : ha;
		hd = b >= 100 && b < 250 ? hash_out(hd) : hd;
	}
	setup(0, 65536);
	play_from_start();
	run(49);
	key(ENG_FN, true);
	step();
	fader(0, 10); /* past the deadband, still the bottom zone (< 2 %) */
	run(50);
	CHECK(E.slot[0].mac.v > 0.0f && E.slot[0].mac.v < 0.02f && E.fx[ENG_FX_F1].tgt < 0);
	fader(0, 600);
	for (int b = 100; b < 600; b++) {
		if (b == 250) {
			CHECK(E.fx[ENG_FX_F1].tgt == 0 && E.fx[ENG_FX_COLOR].tgt == 0 && E.fxs == 1);
			fader(0, 0);
		}
		if (b == 300) {
			key(ENG_FN, false);
		}
		step();
		hb = b >= 400 ? hash_out(hb) : hb;
		hx = b >= 100 && b < 250 ? hash_out(hx) : hx;
	}
	CHECK(E.fx[ENG_FX_F1].tgt < 0 && E.fx[ENG_FX_COLOR].tgt < 0 && E.fxs == 0);
	CHECK(ha == hb); /* back at the bottom: bit-identical */
	CHECK(hx != hd); /* and the excursion did something */
	printf("  fx: macro bottom zone bit-identical to dry (before, during, after)\n");
}

/* Each role's default macro at half travel: the targets' values. */
static void test_fx_roles(void)
{
	float mv = 512.0f / 1023.0f;

	for (int n = 0; n < 4; n++) {
		setup(0, 65536);
		play_from_start();
		run(50);
		key(ENG_FN, true);
		step();
		macro_to(n, 512);
		const struct eng_slot *s = &E.slot[n];

		CHECK(s->mac.v == mv && s->nmt == (n >= 2 ? 3 : 4));
		switch (n) {
		case 0: /* drums: DJ low-pass, resonance, drive (sq), beat repeat at the top */
			CHECK(near(s->dj, ((128.0f + (41.0f - 128.0f) * (mv / (179.0f / 255.0f))) - 128.0f) / 128.0f));
			CHECK(near(E.fx[ENG_FX_F1].k[1], (38.0f + 77.0f * (mv - 0.4f) / 0.4f) / 255.0f));
			float t = (mv - 64.0f / 255.0f) / (191.0f / 255.0f);

			CHECK(E.fx[ENG_FX_COLOR].tgt == 0 && near(E.fx[ENG_FX_COLOR].k[0], 165.0f * t * t / 255.0f));
			CHECK(E.brp.slot < 0 && !s->mbr);
			break;
		case 1: /* bass: DJ low-pass, drive, wow (not yet), send (not yet) */
			CHECK(near(s->dj, ((128.0f + (31.0f - 128.0f) * (mv / 0.8f)) - 128.0f) / 128.0f));
			CHECK(near(E.fx[ENG_FX_COLOR].k[0], 128.0f * mv / 255.0f) && E.fx[ENG_FX_COLOR].k[1] == 0.0f);
			CHECK(s->send == 0.0f);
			break;
		case 2: /* other: blend, send (sq) to the spring on the bus */
			CHECK(near(s->blend, 230.0f * (mv / (179.0f / 255.0f)) * (mv / (179.0f / 255.0f)) / 255.0f));
			t = (mv - 77.0f / 255.0f) / (178.0f / 255.0f);
			CHECK(near(s->send, 153.0f * t * t / 255.0f));
			CHECK(E.fx[ENG_FX_VERB].tgt == ENG_TGT_SEND);
			break;
		default: /* vocals: blend, send, high-pass not yet */
			t = (mv - 51.0f / 255.0f) / (204.0f / 255.0f);
			CHECK(near(s->send, 204.0f * t * t / 255.0f) && s->dj == 0.0f);
			CHECK(E.fx[ENG_FX_VERB].tgt == ENG_TGT_SEND);
			break;
		}
		{ /* every role latches: keeps its value after Function (0.17.0: no spring back) */
			key(ENG_FN, false);
			run(30);
			CHECK(s->mac.v == mv && s->mout);
		}
	}
	printf("  fx: role default macros map their targets and latch (4 roles)\n");
}

/* A v2 macro record (flags bit 2): 6 targets of 4 B, zones by index (in 1/8 of the travel),
 * curves; it latches after Function and lets go at the bottom under Function.
 */
static float zv(int z0, int z1, int curve, int from, int to, float v)
{
	float t0 = (float)((z0 * 255 + 4) / 8) / 255.0f, t1 = (float)((z1 * 255 + 4) / 8) / 255.0f;
	float t = (v - t0) / (t1 - t0);

	t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
	t = curve == 2 ? t * t : curve == 3 ? sqrtf(t) : curve == 4 ? fminf((float)(int)(t * 4.0f) / 3.0f, 1.0f) : t;
	return ((float)from + (float)(to - from) * t) / 255.0f;
}

static void test_macro_v2(void)
{
	static const uint8_t rec[25] = {0x05, 0x04, 0x20, 0, 255, 0x48, 0x02, 128, 0,
					0x01, 0x13, 0, 200, 0x09, 0xF4, 0, 100,
					0x20, 0x00, 255, 128, 0x0D, 0xE0, 255, 60};
	float mv = 700.0f / 1023.0f;

	setup(0, 65536);
	memcpy(E.tl[0].song.stem[0].macro, rec, 25);
	play_from_start();
	run(50);
	key(ENG_FN, true);
	step();
	macro_to(0, 700);
	const struct eng_slot *s = &E.slot[0];
	const struct eng_inst *f = &E.fx[ENG_FX_F1], *c = &E.fx[ENG_FX_COLOR];

	CHECK(s->nmt == 6 && s->mout && f->tgt == 0 && c->tgt == 0);
	CHECK(near(f->k[1], zv(4, 8, 0, 0, 255, mv)) && near(s->dj, (zv(0, 8, 2, 128, 0, mv) * 255.0f - 128.0f) / 128.0f));
	CHECK(near(c->k[0], zv(0, 4, 3, 0, 200, mv)) && near(c->k[2], zv(3, 8, 4, 0, 100, mv)));
	CHECK(near(f->k[8], zv(0, 8, 0, 255, 128, mv)) && near(c->k[3], zv(7, 8, 0, 255, 60, mv)));
	key(ENG_FN, false); /* latched */
	run(100);
	CHECK(s->mac.v == mv && s->mout && c->tgt == 0);
	key(ENG_FN, true); /* under Function, the fader to the bottom: lets go */
	step();
	macro_to(0, 0);
	run(50);
	CHECK(s->mac.v < 0.02f && !s->mout && c->tgt < 0);
	key(ENG_FN, false);
	run(10);
	printf("  fx: v2 macro, 6 targets, zones and curves; latches, lets go at the bottom\n");
}

/* Each chain effect, and each of the studio's macro presets (chains.mjs MACRO_PRESETS on the
 * default chain), at the macro's top on slot 1 of the test song: the change from the dry slot
 * (the output minus the dry run, over the dry's level) is clearly audible, at least AUDIT_DB.
 */
#define AUDIT_DB (-10.0)
static double audit(const uint8_t *chain, const uint8_t *mac)
{
	static int16_t dry[300][2 * ENG_BLOCK];
	double e2d = 0, e2w = 0;

	for (int pass = 0; pass < 2; pass++) {
		setup(0, 65536);
		memcpy(E.tl[0].song.stem[0].chain, chain, 48);
		memcpy(E.tl[0].song.stem[0].macro, mac, 25);
		faders(1023, 0, 0, 0);
		play_from_start();
		run(20);
		if (pass) {
			key(ENG_FN, true);
			step();
			macro_to(0, 900); /* the fader moves: the macro layer takes it */
			macro_to(0, 1023);
			CHECK(E.slot[0].mac.v == 1.0f && E.slot[0].mout);
			key(ENG_FN, false);
		} else {
			run(201); /* the same blocks as the excursion */
		}
		run(200);
		for (int b = 0; b < 300; b++) {
			step();
			for (int i = 0; i < 2 * ENG_BLOCK; i++) {
				if (!pass) {
					dry[b][i] = out[i];
					e2d += (double)out[i] * out[i];
				} else {
					double d = (double)out[i] - dry[b][i];

					e2w += d * d;
				}
			}
		}
	}
	return 10.0 * log10(e2w / (e2d + 1e-9) + 1e-12);
}

static void test_fx_audit(void)
{
	static const struct {
		const char *name;
		uint8_t type, p[9], mac[25];
	} fx[] = {
		{"filter", 1, {128, 0, 0, 128, 0, 133, 0, 0, 255},
		 {0x05, 0x00, 0x00, 128, 30, 0x04, 0x00, 0, 120, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0}},
		{"color", 2, {0, 0, 0, 255, 0, 0, 0, 0, 255},
		 {0x05, 0x00, 0x00, 0, 255, 0x08, 0x00, 0, 150, 0x04, 0x00, 0, 200, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0}},
		{"space", 4, {170, 149, 128, 160, 0, 0, 0, 0, 255},
		 {0x05, 0x20, 0x03, 0, 255, 0x00, 0x00, 170, 230, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0}},
		{"auto-wah", 5, {128, 128, 128, 0, 0, 0, 0, 0, 255},
		 {0x05, 0x00, 0x00, 128, 255, 0x04, 0x00, 128, 255, 0x08, 0x00, 128, 230, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0}},
		{"whammy", 6, {191, 64, 0, 0, 0, 0, 0, 0, 255},
		 {0x05, 0x20, 0x00, 255, 255, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0}},
	};
	/* chains.mjs: apply(defaultChain()) and macroPreset(name, defaultChain()) */
	static const uint8_t defc[48] = {33, 0, 33, 64, 0, 255, 17, 17, 128, 0, 0, 128, 0, 133, 0, 0, 255, 0,
					 0, 0, 255, 0, 0, 0, 0, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0,
					 170, 149, 128, 160, 0, 0, 0, 0, 255, 0, 0, 210, 205};
	static const struct {
		const char *name;
		uint8_t mac[25];
	} pre[] = {
		{"wash", {13, 35, 3, 0, 255, 3, 128, 120, 240, 0, 34, 128, 70, 11, 240, 128, 230, 192, 0, 0, 0, 192, 0, 0, 0}},
		{"dub", {21, 35, 0, 0, 200, 3, 34, 150, 250, 0, 16, 128, 185, 4, 0, 0, 150, 5, 128, 0, 140, 68, 242, 0, 180}},
		{"close", {29, 0, 2, 128, 25, 4, 0, 0, 170, 1, 32, 0, 110, 13, 0, 255, 120, 9, 228, 0, 80, 192, 0, 0, 0}},
		{"lift", {37, 0, 3, 128, 235, 4, 0, 0, 140, 35, 32, 0, 170, 3, 32, 120, 220, 192, 0, 0, 0, 192, 0, 0, 0}},
		{"throw", {45, 68, 0, 0, 255, 192, 0, 0, 0, 192, 0, 0, 0, 192, 0, 0, 0, 192, 0, 0, 0, 192, 0, 0, 0}},
	};

	static const uint8_t none[25] = {0x05, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0,
					 0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0};
	double d0 = audit(defc, none);

	CHECK(d0 < -100.0); /* the measure: a macro with no target is the dry slot */
	for (size_t q = 0; q < sizeof(fx) / sizeof(fx[0]); q++) {
		uint8_t c[48] = {0x21, 0, fx[q].type, 0, 0, 255, 0x11, 0x11};

		memcpy(c + 8, fx[q].p, 9);
		double db = audit(c, fx[q].mac);

		CHECK(db > AUDIT_DB);
		printf("  audit %s at the macro's top: %.1f dB from dry\n", fx[q].name, db);
	}
	for (size_t q = 0; q < sizeof(pre) / sizeof(pre[0]); q++) {
		double db = audit(defc, pre[q].mac);

		/* (throw is the send alone: the test song's right is -left / 2, a mono sum 12 dB down) */
		CHECK(db > (q == 4 ? AUDIT_DB - 12.0 : AUDIT_DB));
		printf("  audit preset %s at the top: %.1f dB from dry\n", pre[q].name, db);
	}
}

/* Function entry: the macro holds until its fader moves, then glides onto a 1/16 point. */
static void test_fx_macro_glide(void)
{
	setup(1, 65536);
	play_from_start();
	run(100);
	key(ENG_FN, true);
	step();
	CHECK(E.slot[1].mwait);
	fader(1, 1022); /* inside the deadband */
	run(2);
	CHECK(E.slot[1].mwait && E.slot[1].mac.v == 0.0f);
	fader(1, 700);
	uint64_t t0 = E.T;
	int64_t m0 = E.M;

	step();
	int64_t m1 = m0 + (int64_t)(E.slot[1].mglide_end - t0);

	CHECK(!E.slot[1].mwait && E.slot[1].mglide);
	CHECK(m1 - m0 >= 1440 && m1 - m0 < 1440 + 6000 && m1 % 6000 == 0);
	while (E.T + ENG_BLOCK <= E.slot[1].mglide_end) {
		step();
	}
	step();
	run(1);
	CHECK(E.slot[1].mac.v == 700.0f / 1023.0f);
	key(ENG_FN, false);
	run(2);
	fader(1, 100); /* the volume layer again: the macro stays */
	run(100);
	CHECK(E.slot[1].mac.v == 700.0f / 1023.0f);
	printf("  fx: macro layer glide lands on 1/16\n");
}

/* 8 voices (budget 340): the effects that fit, the last latch refused with a nack. */
static void eight_voices(void)
{
	setup(0, 65536);
	play_from_start();
	cue_next(1);
	key(ENG_FWD, true);
	step();
	faders(0, 0, 0, 0);
	step();
	faders(512, 512, 512, 512);
	run(300);
	key(ENG_FWD, false);
	step();
}

/* ---- the CPU cap (the default cost table) ---- */

/* The reads' CPU of nv voices at 1.0x (95 blk/s each, at most 500 requests a second). */
static int read_cy(int nv)
{
	uint64_t b = (uint64_t)nv * (95u * 65536u + 3277u), rq = b / 4 < (500ull << 16) ? b / 4 : 500ull << 16; /* READ_BATCH */

	return (int)((rq * E.cfg.rd_req_us + b * E.cfg.rd_blk_us) * ENG_CPU_FRAME / 1000000u >> 16);
}

static int cap_left(int xf1, int rs, int xfrs, int cut)
{
	const uint16_t *cy = eng_cycles;
	int steady = 4 - xf1 - rs - xfrs - cut; /* slots at 1.0x alone */

	return ENG_CPU_FRAME * 85 / 100 - cy[ENG_CY_OVERHEAD] - read_cy(4 + xf1 + xfrs) - steady * cy[ENG_CY_VOICE] -
	       rs * cy[ENG_CY_RESAMPLE] - cut * cy[ENG_CY_CUT] - xf1 * 2 * cy[ENG_CY_XFADE] -
	       xfrs * (cy[ENG_CY_XFADE] + cy[ENG_CY_RESAMPLE]);
}

/* Mute: a cut slot frees its voice once silent, skips rendering, and sounds again bit-exact. */
static uint32_t cut_run(bool cut, int *stale)
{
	uint32_t h = 2166136261u;

	setup_cap(1);
	play_from_start();
	run(400);
	if (cut) {
		tap(ENG_T4);
	} else {
		run(2);
	}
	run(1000);
	*stale = E.slot[3].va >= 0 && E.voice[E.slot[3].va].stale;
	if (cut) {
		tap(ENG_T4);
	} else {
		run(2);
	}
	run(2);
	for (int b = 0; b < 400; b++) {
		step();
		h = hash_out(h);
	}
	return h;
}

static void test_cpu_cap(void)
{
	const uint16_t *cy = eng_cycles;
	int st, st0;

	/* rows: the budget left for effects by voice state */
	setup_cap(1);
	play_from_start();
	run(50);
	CHECK(eng_fx_budget(&E) == cap_left(0, 0, 0, 0));
	tap(ENG_T4);
	CHECK(E.slot[3].cut && eng_fx_budget(&E) == cap_left(0, 0, 0, 1));
	tap(ENG_T4);
	CHECK(!E.slot[3].cut && eng_fx_budget(&E) == cap_left(0, 0, 0, 0));
	/* mix-in by faders to a 1.0x song: one slot crossfades, the other three are refused
	 * (nack, the slot plays on alone; a second crossfade's voices and reads are over the cap),
	 * nothing underruns
	 */
	cue_next(1);
	CHECK(E.tl[E.cue].inc_q == 1ull << 32);
	key(ENG_FWD, true);
	step();
	faders(0, 0, 0, 0);
	step();
	uint32_t nk = E.nacks;

	faders(512, 512, 512, 512);
	run(200);
	CHECK(E.nacks == nk + 3 && voices_used() == 5);
	CHECK(E.slot[0].vb >= 0 && E.slot[1].vb < 0 && E.slot[2].vb < 0 && E.slot[3].vb < 0);
	CHECK(E.slot[1].xdead && E.slot[2].xdead && E.slot[3].xdead);
	CHECK(eng_fx_budget(&E) == cap_left(1, 0, 0, 0) && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	run(500);
	CHECK(E.underruns == 0 && P.bad == 0);
	key(ENG_FWD, false);
	step();

	/* an un-cut that would break the cap is refused: the slot stays cut (the cap tightened
	 * through the overhead, as a tuning record would)
	 */
	setup_cap(1);
	play_from_start();
	run(50);
	tap(ENG_T4);
	int left = eng_fx_budget(&E) - eng_fx_cycles(&E);

	E.cfg.cost[ENG_CY_OVERHEAD] += left - (cy[ENG_CY_VOICE] - cy[ENG_CY_CUT]) + 1;
	nk = E.nacks;
	tap(ENG_T4);
	CHECK(E.nacks == nk + 1 && E.slot[3].cut && E.slot[3].mute.tgt == 0.0f);
	CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
	E.cfg.cost[ENG_CY_OVERHEAD]--;
	tap(ENG_T4);
	CHECK(E.nacks == nk + 1 && !E.slot[3].cut && E.slot[3].mute.tgt == 1.0f);
	CHECK(eng_fx_cycles(&E) == eng_fx_budget(&E));

	/* the silent voice is not rendered; when it sounds again the mix is sample-exact */
	uint32_t a = cut_run(false, &st0), b = cut_run(true, &st);

	CHECK(!st0 && st && a == b);

	/* take all over the cap (its crossfade does not fit): refused whole, once, nothing waits
	 * for a bar; asked again with room it goes, one slot per bar (a tapped tempo: no skip)
	 */
	setup_cap(1);
	E.capacity = 1300; /* the queued slot's reads fit: only the CPU cap refuses */
	play_from_start();
	run(50);
	cue_next(1);
	left = eng_fx_budget(&E) - eng_fx_cycles(&E);
	uint16_t over = E.cfg.cost[ENG_CY_OVERHEAD];

	E.cfg.cost[ENG_CY_OVERHEAD] += left - (2 * cy[ENG_CY_XFADE] - cy[ENG_CY_VOICE]) -
				       (read_cy(5) - read_cy(4)) + 1;
	E.tap_bpm = E.bpm;
	nk = E.nacks;
	take_all(ENG_FWD);
	run(2100); /* two bars */
	CHECK(E.nacks == nk + 1 && E.nk.why == ENG_NK_CPU && E.npend == 0 && voices_used() == 4);
	for (int n = 0; n < 4; n++) {
		CHECK(E.voice[E.slot[n].va].tl == 0);
	}
	E.cfg.cost[ENG_CY_OVERHEAD] = over;
	E.tap_bpm = 0;
	nk = E.nacks;
	take_all(ENG_FWD);
	int64_t t0 = E.M;

	for (int i = 0; i < 6000 && (E.voice[E.slot[0].va].tl == 0 || E.voice[E.slot[1].va].tl == 0 ||
				     E.voice[E.slot[2].va].tl == 0 || E.voice[E.slot[3].va].tl == 0 ||
				     voices_used() > 4); i++) {
		step();
		CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
		int snd = 0;

		for (int v = 0; v < ENG_VOICES; v++) {
			snd += E.voice[v].tl >= 0 && !E.voice[v].hold;
		}
		CHECK(snd <= 5); /* one slot crossfades at a time (the next one waits, held) */
	}
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].vb < 0 && E.voice[E.slot[n].va].tl != 0);
	}
	CHECK(E.nacks == nk && E.M - t0 <= 5 * 96000 && E.underruns == 0 && P.bad == 0);
}

/* Latch id on tgt: the verdict is the cost table's (cycles + its cost <= budget); a refusal
 * nacks and leaves the instance where it was.
 */
static int adm_rows;

static void adm(int id, int tgt, int cost)
{
	int before = eng_fx_cycles(&E), tgt0 = E.fx[id].tgt;

	cost = tgt0 == tgt ? 0 : cost; /* already there: nothing new to admit */
	bool fits = before + cost <= eng_fx_budget(&E);
	uint32_t nk = E.nacks;
	bool ok = eng_fx_latch(&E, id, tgt);

	CHECK(ok == fits);
	CHECK(ok ? eng_fx_cycles(&E) == before + cost : E.nacks == nk + 1 && E.fx[id].tgt == tgt0);
	/* a refusal's read-out: over the cap, the model with the effect on top */
	CHECK(ok || (E.nk.why == ENG_NK_CPU && E.nk.ask == model_now() + cost && E.nk.ask > ENG_CPU_FRAME * E.cfg.budget_pct / 100));
	adm_rows++;
}

static void test_fx_admission(void)
{
	const uint16_t *cy = eng_cycles;

	adm_rows = 0;
	eight_voices();
	CHECK(voices_used() == 8 && eng_fx_budget(&E) == 340);
	adm(ENG_FX_VERB, ENG_TGT_SEND, cy[ENG_CY_VERB] + cy[ENG_CY_SEND]);
	adm(ENG_FX_COLOR, ENG_TGT_MASTER, cy[ENG_CY_COLOR]);
	adm(ENG_FX_DUCK, ENG_TGT_MASTER, cy[ENG_CY_DUCK]);
	adm(ENG_FX_F1, 0, cy[ENG_CY_FILTER]);
	CHECK(eng_fx_latch(&E, ENG_FX_VERB, -1));
	run(12); /* faded out: bypassed */
	CHECK(E.fx[ENG_FX_VERB].tgt < 0);
	adm(ENG_FX_COLOR, ENG_TGT_MASTER, cy[ENG_CY_COLOR]);
	adm(ENG_FX_DUCK, ENG_TGT_MASTER, cy[ENG_CY_DUCK]);
	adm(ENG_FX_F1, 0, cy[ENG_CY_FILTER]);
	adm(ENG_FX_COLOR2, 1, cy[ENG_CY_COLOR]);
	/* a busy instance never moves */
	CHECK(!eng_fx_latch(&E, ENG_FX_COLOR, 0) && E.fx[ENG_FX_COLOR].tgt == ENG_TGT_MASTER);
	CHECK(E.nk.why == ENG_NK_BUSY && !E.nk.ask); /* (not the cap's refusal: no number) */
	/* a number left by a refusal that ended without a flash is nobody else's: a refusal that
	 * never reaches a latch stays busy, and the cap's next one shows its own
	 */
	E.nk.over = 1500;
	CHECK(!eng_fx_latch(&E, ENG_FX_COLOR, ENG_TGT_SEND) && E.nk.why == ENG_NK_BUSY && !E.nk.ask);
	E.nk.over = 1500;
	CHECK(!eng_fx_latch(&E, ENG_FX_COLOR, 0) && E.nk.why == ENG_NK_BUSY && !E.nk.ask);
	E.nk.over = 1500;
	adm(ENG_FX_GRAIN, ENG_TGT_MASTER, cy[ENG_CY_GRAIN]); /* (8 voices: it does not fit) */
	CHECK(E.nk.why == ENG_NK_CPU && E.nk.ask != 1500);
	/* dearer modes: admitted like a latch, a refusal keeps the mode */
	CHECK(eng_fx_latch(&E, ENG_FX_COLOR, -1) && eng_fx_latch(&E, ENG_FX_DUCK, -1));
	run(12);
	for (int n = 0; n < 4; n++) {
		adm(ENG_FX_F1 + n, n, cy[ENG_CY_FILTER]);
	}
	adm(ENG_FX_DUCK, ENG_TGT_MASTER, cy[ENG_CY_DUCK]);
	for (int n = 0; n < 4; n++) {
		int before = eng_fx_cycles(&E);
		bool fits = before + cy[ENG_CY_SCOOP] - cy[ENG_CY_FILTER] <= eng_fx_budget(&E);
		uint32_t nk = E.nacks;

		CHECK(eng_fx_knob(&E, ENG_FX_F1 + n, 4, FX_SCOOP) == fits);
		CHECK(fits ? E.fx[ENG_FX_F1 + n].k[4] == FX_SCOOP / 255.0f
			   : E.fx[ENG_FX_F1 + n].k[4] == 0.0f && E.nacks == nk + 1);
		adm_rows++;
	}
	adm(ENG_FX_FM, ENG_TGT_MASTER, cy[ENG_CY_FILTER]);
	/* 4 voices (700): filters, color, duck, beat repeat until the budget refuses */
	setup(0, 65536);
	play_from_start();
	run(50);
	CHECK(eng_fx_budget(&E) == 700);
	for (int id = 0; id < ENG_FX_N; id++) {
		int tgt = id < ENG_FX_FM ? id : id == ENG_FX_VERB ? ENG_TGT_SEND
					     : id == ENG_FX_BREP ? 0 : ENG_TGT_MASTER;
		int c = id <= ENG_FX_FM ? cy[ENG_CY_FILTER] : id <= ENG_FX_COLOR2 ? cy[ENG_CY_COLOR]
			: id == ENG_FX_VERB ? cy[ENG_CY_VERB] + cy[ENG_CY_SEND]
			: id == ENG_FX_WAH ? cy[ENG_CY_WAH] : id == ENG_FX_DUCK ? cy[ENG_CY_DUCK]
			: id == ENG_FX_GRAIN ? cy[ENG_CY_GRAIN] : id >= ENG_FX_SHIFT ? cy[ENG_CY_SHIFT]
							      : cy[ENG_CY_BREP];

		adm(id, tgt, c);
	}
	CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
	run(200);
	CHECK(E.underruns == 0);
	/* the CPU guard: the newest effect fades out */
	int newest = -1;

	for (int id = 0; id < ENG_FX_N; id++) {
		newest = E.fx[id].tgt >= 0 && (newest < 0 || E.fx[id].seq > E.fx[newest].seq) ? id : newest;
	}
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(12);
	CHECK(newest >= 0 && E.cpu_fades == 1 && E.fx[newest].tgt < 0);
	printf("  fx: admission from the cost table, %d rows (fits / refused + nack), cpu guard\n",
	       adm_rows);
}

/* The tape stop curve: (1 - t / T)^1.8 over 2 beats (the default knobs). */
static void test_fx_tape(void)
{
	double worst = 0.0;

	setup(1, 65536);
	play_from_start();
	run(500);
	key(ENG_FN, true);
	step();
	brk_press();
	step();
	CHECK(E.tape_T == 48000);
	for (int b = 0; b < 600 && E.tape_v > 0.0f; b++) {
		double f = (double)(E.tape_t - ENG_BLOCK) / E.tape_T, /* tape_v: this block's start */ want = pow(1.0 - (f > 1.0 ? 1.0 : f), 1.8);

		worst = fabs(E.tape_v - want) > worst ? fabs(E.tape_v - want) : worst;
		step();
	}
	CHECK(worst < 1e-3 && E.tape_v == 0.0f);
	key(ENG_RWD, false);
	run(300);
	key(ENG_FN, false);
	run(10);
	printf("  fx: tape stop follows (1 - t/T)^1.8 over 2 beats (worst %.1g)\n", worst);
}

/* Beat repeat from the drums macro's top zone; stutter; retrigger; release rejoins. */
static void test_fx_brep(void)
{
	setup(0, 65536);
	play_from_start();
	run(200);
	key(ENG_FN, true);
	step();
	fader(0, 900); /* past the deadband */
	step();
	macro_to(0, 1023);
	CHECK(E.brp.slot == 0 && E.voice[E.slot[0].va].br);
	CHECK(E.brp.lz - E.brp.la == 1500); /* 1/16 beat at 120 BPM (step4 at the top) */
	CHECK(E.brp.la % 1500 == 0);        /* started on the grid */
	run(100);
	CHECK(E.brp.n >= 5 && E.brp.g == 1.0f); /* the decay knob defaults to 0 */
	eng_fx_knob(&E, ENG_FX_BREP, 1, 128);
	run(20);
	CHECK(E.brp.g < 1.0f);
	fader(0, 0);
	run(100);
	CHECK(E.brp.slot < 0 && !E.voice[E.slot[0].va].br);
	CHECK(E.voice[E.slot[0].va].ipos == E.tl[0].S); /* rejoined its timeline */
	key(ENG_FN, false);
	run(20);
	/* stutter: half length, 2 repeats, then rejoins */
	CHECK(eng_fx_latch(&E, ENG_FX_BREP, 1));
	run(12);
	CHECK(eng_fx_fire(&E, ENG_ACT_STUTTER, 1) && E.brp.half && E.brp.max == 2);
	run(400);
	CHECK(E.brp.slot < 0 && E.voice[E.slot[1].va].ipos == E.tl[0].S);
	CHECK(!eng_fx_fire(&E, ENG_ACT_STUTTER, 2)); /* not latched there */
	/* the spring's knock and crash went with it: the echo-verb has no actions */
	CHECK(eng_fx_latch(&E, ENG_FX_VERB, ENG_TGT_MASTER) && !eng_fx_fire(&E, ENG_ACT_0, 0) &&
	      !eng_fx_fire(&E, ENG_ACT_1, 0));
	run(50);
	CHECK(E.underruns == 0 && P.bad == 0);
	printf("  fx: beat repeat on the grid, decays, releases, stutter rejoins\n");
}

/* Function: a macro waits for a real move (mac_pickup, 20 of 1023), not the faders' noise. */
static void test_fx_pickup(void)
{
	setup(0, 65536);
	play_from_start();
	faders(700, 700, 700, 700);
	run(50);
	key(ENG_FN, true);
	step();
	for (int i = 0; i < 40; i++) {
		fader(i & 3, 700 + (i * 7 % 39) - 19); /* within 19 of where Function found them */
		run(2);
	}
	run(50);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].mwait && E.slot[n].mac.v == 0.0f && !E.slot[n].mout);
	}
	fader(1, 720);
	run(100);
	CHECK(!E.slot[1].mwait && E.slot[1].mac.v > 0.6f && E.slot[1].mout && E.slot[0].mwait);
	key(ENG_FN, false);
	run(20);
	printf("  fx: macro pickup waits for a 20 / 1023 move, fader noise wakes nothing\n");
}

/* Back on the home layer a slot's volume holds until its fader moves there: a fader moved
 * under Function (then a touch's noise as it lets go), or under a Track pressed inside the
 * Function hold and let go after it (the rail freeze: its first read after the release is where
 * it was left), never jumps the volume.
 */
static void test_layer_pickup(void)
{
	setup(0, 65536);
	play_from_start();
	faders(500, 500, 500, 500);
	run(50);
	faders(600, 600, 600, 600); /* picked up: the volumes follow */
	run(100);
	key(ENG_FN, true); /* Function, then a Track inside it: the faders read nothing */
	run(5);
	key(ENG_T1, true);
	run(20);
	key(ENG_FN, false);
	run(5);
	key(ENG_T1, false); /* the layer ends here, with the freeze */
	run(12);
	fader(0, 900); /* the first read after the freeze: moved under the keys */
	run(100);
	CHECK(E.slot[0].wait && E.slot[0].vol.v == 600.0f / 1023.0f && E.slot[0].mac.v == 0.0f);
	fader(0, 930); /* a move on the home layer: picks up */
	run(100);
	CHECK(!E.slot[0].wait && E.slot[0].vol.v > 0.9f);
	key(ENG_FN, true); /* Function: fader 2 is its macro */
	step();
	fader(1, 200);
	run(20);
	key(ENG_FN, false);
	step();
	fader(1, 205); /* the touch lets go: noise, not a move */
	run(100);
	CHECK(E.slot[1].wait && E.slot[1].vol.v == 600.0f / 1023.0f);
	fader(1, 240);
	run(100);
	CHECK(!E.slot[1].wait && E.slot[1].vol.v < 0.25f);
	key(ENG_FN, true); /* and back: the macros hold too */
	step();
	fader(0, 925);
	run(20);
	CHECK(E.slot[0].mwait);
	key(ENG_FN, false);
	run(20);
	printf("  layer pickup: a fader moved under Function holds its volume until moved\n");
}

/* Cuts and rides overlap: a fader that followed the hand before a Track, Play or vol key keeps
 * following after it, on the same layer. Its first read after the release (moved under the key)
 * is not acted on; once it has held still THAW_SCANS scans, or the next read agrees with it,
 * the value glides 20 ms to the hand: no pickup wait, no step. A reading that still moves
 * (the rail settling, a fast hand) is not taken before it is still or the 60 ms window ends.
 */
static void test_thaw_ride(void)
{
	struct eng_slot *s = &E.slot[1];
	float v0, top = 0.0f;
	int b, t0 = -1, t1 = -1, ms20 = 10; /* blocks */

	setup(0, 65536);
	play_from_start();
	faders(500, 500, 500, 500);
	run(50);
	faders(600, 600, 600, 600); /* picked up: the volumes follow */
	run(100);
	CHECK(!s->wait && s->vol.v == 600.0f / 1023.0f);
	/* (a) a still hand: taken after the stable time, then a 20 ms ramp */
	key(ENG_T1, true);
	run(20);
	key(ENG_T1, false);
	run(12); /* the scan's settle */
	fader(1, 900);
	v0 = s->vol.v;
	for (b = 0; b < 40; b++) {
		step();
		float d = s->vol.v - v0;

		top = d > top ? d : top;
		t0 = t0 < 0 && d > 0.0f ? b : t0;
		t1 = t1 < 0 && s->vol.v == 900.0f / 1023.0f ? b : t1;
		v0 = s->vol.v;
	}
	CHECK(t0 == 9 && t1 - t0 == ms20 - 1 && !s->wait); /* 2 scans and 2 ms; 20 ms */
	CHECK(top < 1.05f * (300.0f / 1023.0f) / (float)ms20); /* linear: no step */
	printf("  thaw ride: a fader moved under a Track is taken %d ms after its first read, "
	       "%d ms glide, largest block step %.4f\n", 2 * t0, 2 * (t1 - t0 + 1), (double)top);
	/* (b) the next read agrees: taken at once */
	key(ENG_VDN, true);
	run(20);
	key(ENG_VDN, false);
	run(12);
	fader(1, 700);
	run(4);
	CHECK(s->vol.v == 900.0f / 1023.0f);
	fader(1, 704);
	step();
	CHECK(s->vol.v < 900.0f / 1023.0f);
	run(ms20);
	CHECK(s->vol.v == 704.0f / 1023.0f);
	/* (c) the rail still settling: reads that disagree are not acted on */
	key(ENG_T2, true);
	run(20);
	key(ENG_T2, false);
	key(ENG_T2, true); /* (Track 2's latch back off) */
	run(20);
	key(ENG_T2, false);
	run(12);
	fader(1, 300);
	run(4);
	fader(1, 350);
	run(4);
	fader(1, 380);
	run(3);
	CHECK(s->vol.v == 704.0f / 1023.0f);
	fader(1, 384);
	run(ms20 + 1);
	CHECK(s->vol.v == 384.0f / 1023.0f);
	/* (d) a hand that never stops: held to the end of the 60 ms window, then it follows */
	key(ENG_T1, true);
	run(20);
	key(ENG_T1, false);
	run(12);
	for (b = 0; b < 8; b++) {
		fader(1, 400 + 40 * b);
		run(4);
		CHECK(b > 3 || s->vol.v == 384.0f / 1023.0f);
		CHECK(b < 6 || s->vol.v != 384.0f / 1023.0f);
	}
	run(ms20);
	CHECK(s->vol.v == 680.0f / 1023.0f);
	/* (e) a cut rhythm with a ride: at the end of every gap the volume is at the hand */
	for (b = 0; b < 8; b++) {
		key(ENG_T1, true);
		run(30);
		key(ENG_T1, false);
		run(12);
		fader(1, 650 - 30 * b); /* 30 of 1023 under each press, then on in the gap */
		run(40);
		CHECK(s->vol.v == (float)(650 - 30 * b) / 1023.0f && !s->wait);
		fader(1, 640 - 30 * b);
		run(10);
		CHECK(s->vol.v == (float)(640 - 30 * b) / 1023.0f);
	}
	/* (f) a key before the read is taken: frozen again, nothing acted on */
	key(ENG_T1, true);
	run(20);
	key(ENG_T1, false);
	run(12);
	fader(1, 900);
	run(5);
	key(ENG_T1, true);
	run(40);
	CHECK(s->vol.v == 430.0f / 1023.0f);
	key(ENG_T1, false);
	run(12 + ms20 + ms20 + 1); /* no read (the fader did not move again): it holds */
	CHECK(s->vol.v == 430.0f / 1023.0f && !s->wait);
	fader(1, 903); /* the next read is a move */
	run(2);
	CHECK(s->vol.v == 903.0f / 1023.0f);
	/* (g) under Function the macro rides the same way */
	key(ENG_FN, true);
	step();
	fader(1, 100);
	run(200);
	CHECK(!s->mwait && s->mac.v == 100.0f / 1023.0f);
	key(ENG_T3, true);
	run(20);
	key(ENG_T3, false);
	run(12);
	fader(1, 500);
	run(ms20 + ms20 + 1);
	CHECK(!s->mwait && s->mac.v == 500.0f / 1023.0f && s->vol.v == 903.0f / 1023.0f);
	key(ENG_FN, false);
	run(20);
	CHECK(s->wait);
	printf("  thaw ride: agreeing reads take at once, settling reads wait, a moving hand follows "
	       "after 60 ms, 8 cuts with a ride land every gap, macros too\n");
}

/* The CPU guard over a macro: what it fades stays out while the macro is held up (the beat
 * repeat's voice rejoins its timeline), and comes back once the macro has been to the bottom.
 */
static void test_fx_guard(void)
{
	int ev = 0;

	setup(0, 65536);
	play_from_start();
	run(200);
	key(ENG_FN, true);
	step();
	fader(0, 900);
	step();
	macro_to(0, 1023);
	CHECK(E.brp.slot == 0 && E.fx[ENG_FX_BREP].on);
	while (E.fx[ENG_FX_BREP].tgt >= 0 && ev < 8) {
		eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
		run(12);
		ev++;
	}
	run(300); /* the macro held at the top all along */
	CHECK(E.fx[ENG_FX_BREP].tgt < 0 && E.brp.slot < 0 && !E.voice[E.slot[0].va].br);
	CHECK(E.voice[E.slot[0].va].ipos == E.tl[0].S);
	CHECK(E.cpu_fades == (uint32_t)ev);
	for (int id = 0; id < ENG_FX_N; id++) {
		CHECK(E.fx[id].tgt < 0 || E.fx[id].on); /* nothing faded came back */
	}
	macro_to(0, 0);
	macro_to(0, 1023);
	CHECK(E.brp.slot == 0 && E.fx[ENG_FX_BREP].on);
	macro_to(0, 0);
	/* the vocals' send: the macro asks for the bus spring every block it is up */
	fader(3, 900);
	step();
	macro_to(3, 1023);
	CHECK(E.fx[ENG_FX_VERB].tgt == ENG_TGT_SEND && E.fx[ENG_FX_VERB].on);
	for (int i = 0; i < 8 && E.fx[ENG_FX_VERB].tgt >= 0; i++) {
		eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
		run(12);
	}
	run(300);
	CHECK(E.fx[ENG_FX_VERB].tgt < 0);
	key(ENG_FN, false);
	run(20);
	CHECK(E.underruns == 0 && P.bad == 0);
	printf("  fx: cpu guard over a macro: %d fades, out until the macro's bottom\n", ev);
}

/* Each role's default macro swept bottom -> top on sines: no level jump > 1 dB at the bottom
 * zone's edge, no step beyond what the held settings themselves make.
 */
static void test_fx_sweeps(void)
{
	sine_mode = true;
	make_songs();
	for (int n = 0; n < 4; n++) {
		setup(0, 65536);
		faders(n == 0 ? 1023 : 0, n == 1 ? 1023 : 0, n == 2 ? 1023 : 0, n == 3 ? 1023 : 0);
		run(300);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		run(50);
		key(ENG_FN, true);
		step();
		fader(n, 0);
		run(50);
		double edge_before = 0.0, edge_after = 0.0, dmax_static = 0.0, dmax_move = 0.0;
		int edge = -1, prev = out[2 * (ENG_BLOCK - 1)];
		bool was = false;

		for (int p = 0; p <= 1023; p += 8) {
			fader(n, p);
			for (int b = 0; b < 12; b++) {
				double e = 0.0, dm = 0.0;

				step();
				for (int i = 0; i < ENG_BLOCK; i++) {
					int d = out[2 * i] - prev;

					prev = out[2 * i];
					dm = abs(d) > dm ? abs(d) : dm;
					e += (double)out[2 * i] * out[2 * i];
				}
				if (b < 6) {
					dmax_move = dm > dmax_move ? dm : dmax_move;
				} else {
					dmax_static = dm > dmax_static ? dm : dmax_static;
				}
				if (!was && E.slot[n].mout) { /* the edge: 6 blocks before vs 6 after */
					edge = p;
				}
				if (edge < 0 && b >= 6) {
					edge_before = e;
				} else if (edge == p && b >= 6 && edge_after == 0.0) {
					edge_after = e;
				}
				was = E.slot[n].mout;
			}
		}
		double jump = 10.0 * log10(edge_after / edge_before);

		printf("  fx sweep role %d: bottom edge %+.2f dB, step %.0f moving / %.0f held\n", n,
		       jump, dmax_move, dmax_static);
		CHECK(edge > 0 && fabs(jump) <= 1.0);
		CHECK(dmax_move <= 1.5 * dmax_static + 50.0);
		key(ENG_FN, false);
		run(10);
		CHECK(E.underruns == 0);
	}
	sine_mode = false;
	make_songs();
}

/* Effects on, a scripted Function + fader session: the same samples every run (and at -O3). */
static uint32_t script_fx(void)
{
	uint32_t h = 2166136261u;

	setup(1, 65536);
	play_from_start();
	key(ENG_FN, true);
	for (int b = 0; b < 3000; b++) {
		if (b % 53 == 0) {
			fader((b / 53) % 4, (b * 61) % 1024);
		}
		if (b == 1500) {
			eng_fx_latch(&E, ENG_FX_WAH, ENG_TGT_MASTER);
			eng_fx_latch(&E, ENG_FX_DUCK, ENG_TGT_MASTER);
			eng_fx_knob(&E, ENG_FX_DUCK, 2, 0);
		}
		step();
		h = hash_out(h);
	}
	key(ENG_FN, false);
	return h;
}

static void test_determinism_fx(void)
{
	uint32_t a = script_fx(), b = script_fx();

	CHECK(a == b);
	printf("  determinism (effects): %08x\n", a);
}

/* ---- chains (phase 4b) ---- */

enum { T_EMPTY, T_FILTER, T_COLOR, T_SPACE = 4, T_WAH, T_WHAMMY }; /* (3 was granular: reads empty) */

static int nref, ref_ev[32][2];

static void p_trace(void *ctx, uint32_t blk, const struct eng_ev *ev)
{
	(void)ctx;
	(void)blk;
	if (ev->type == ENG_EV_REFUSE && nref < 32) {
		ref_ev[nref][0] = ev->a;
		ref_ev[nref][1] = ev->v;
		nref++;
	}
}

/* The test's node params: each effect's defaults (a filter resting low-passed at ~270 Hz, a
 * color at half drive); kn[] overrides p1..p8 (-1 = keep).
 */
static void node_params(uint8_t *p, int t)
{
	static const uint8_t def[7][ENG_KNOBS] = {
		{0},
		{40, 0, 0, 128, 0, 133, 0, 0, 255},
		{128, 0, 0, 255, 0, 0, 0, 0, 255},
		{192, 128, 128, 32, 128, 170, 0, 0, 255},
		{170, 149, 128, 64, 0, 0, 0, 0, 255},
		{128, 128, 128, 0, 0, 0, 0, 0, 255},
		{191, 64, 0, 0, 0, 0, 0, 0, 255},
	};

	memcpy(p, def[t], ENG_KNOBS);
}

/* A custom chain record: node types (node 1 first), on-at-start bits, split, crossover,
 * blend; the test's params, grids 1/16 beat.
 */
static void rec_make(uint8_t *r, int t0, int t1, int t2, int t3, int on, int split, int xo,
		     int blend)
{
	struct eng_chain c;
	int t[4] = {t0, t1, t2, t3};

	memset(&c, 0, sizeof(c));
	for (int k = 0; k < 4; k++) {
		c.type[k] = (uint8_t)t[k];
		c.grid[k] = 1;
		node_params(c.param[k], t[k]);
	}
	c.on = (uint8_t)on;
	c.split = (uint8_t)split;
	c.xo = (uint8_t)xo;
	c.xf = 86; /* 150 Hz */
	c.blend = (uint8_t)blend;
	eng_chain_pack(&c, r);
}

/* Song i, stem n gets chain record r (NULL = all zero: the default). */
static void song_chain(int i, int n, const uint8_t *r)
{
	uint8_t *h = img + (size_t)i * SLEN * 512;

	if (r) {
		memcpy(h + 200 + 48 * n, r, 48);
	} else {
		memset(h + 200 + 48 * n, 0, 48);
	}
	le32(h + 508, eng_crc32(h, 508));
}

static void songs_plain(void)
{
	for (int i = 0; i < NSONG; i++) {
		for (int n = 0; n < 4; n++) {
			song_chain(i, n, NULL);
		}
		uint8_t *h = img + (size_t)i * SLEN * 512; /* no chord sound, key C, no note track */

		h[29] = 0;
		memset(h + 120, 0, 16);
		memset(h + 492, 0, 8);
		le32(h + 508, eng_crc32(h, 508));
	}
}

/* The record packs and unpacks to the same chain; the vector is shared with the Python
 * mirror (tools/tests/test_sprl_song.py); zero = the default chain.
 */
static void test_chain_record(void)
{
	static const char *hex = "0d56125405c810540102030405060708090b0c0d0e0f1011121315161718191a1b"
				 "1c1d1f20212223242526270598efbe";
	uint8_t want[48], rec[48];
	struct eng_chain c, d;

	for (int i = 0; i < 48; i++) {
		unsigned v;

		sscanf(hex + 2 * i, "%2x", &v);
		want[i] = (uint8_t)v;
	}
	memset(&c, 0, sizeof(c));
	memcpy(c.type, (uint8_t[]){T_COLOR, T_FILTER, T_SPACE, T_WAH}, 4);
	memcpy(c.grid, (uint8_t[]){0, 1, 4, 5}, 4);
	c.on = 0x5;
	c.xo = 2;
	c.split = 1;
	c.xf = 86;
	c.blend = 200;
	c.capture = 5;
	c.gtex = 0x98; /* reversed 1 in 2, pitch +-3 st, spread 1/2 */
	c.tag = 0xBEEF;
	for (int k = 0; k < 4; k++) {
		for (int i = 0; i < ENG_KNOBS; i++) {
			c.param[k][i] = (uint8_t)(10 * k + i + 1);
		}
	}
	eng_chain_pack(&c, rec);
	CHECK(memcmp(rec, want, 48) == 0);
	CHECK(eng_chain_parse(rec, &d) && memcmp(&c, &d, sizeof(c)) == 0);
	memset(rec, 0, 48);
	CHECK(!eng_chain_parse(rec, &d) && d.type[0] == T_FILTER && d.type[3] == T_SPACE &&
	      d.blend == 255 && d.grid[2] == 1 && !d.on && !d.xo);
	printf("  chain record: pack / parse round trip, the shared vector, zero = default\n");
}

/* Slot 1 alone on sines, a chain set by a scene override, settled; hash of the next blocks. */
static uint32_t chain_render(const uint8_t *rec, int blocks)
{
	uint32_t h = 2166136261u;

	setup(0, 65536);
	faders(1023, 0, 0, 0);
	run(300);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(20);
	eng_chain_set(&E, 0, rec);
	run(100);
	for (int b = 0; b < blocks; b++) {
		step();
		h = hash_out(h);
	}
	return h;
}

/* Filter > color and color > filter: the nodes run in chain order, and it is heard. */
static void test_chain_order(void)
{
	uint8_t a[48], b[48];
	uint32_t ha, hb, hd;

	sine_mode = true;
	make_songs();
	rec_make(a, T_FILTER, T_COLOR, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255);
	rec_make(b, T_COLOR, T_FILTER, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255);
	ha = chain_render(a, 200);
	CHECK(E.slot[0].ninst[0] == ENG_FX_F1 && E.slot[0].ninst[1] == ENG_FX_COLOR);
	hb = chain_render(b, 200);
	CHECK(E.slot[0].ninst[0] == ENG_FX_COLOR && E.slot[0].ninst[1] == ENG_FX_F1);
	hd = chain_render((const uint8_t[48]){0}, 200); /* the default: all bypassed */
	CHECK(ha != hb && ha != hd && hb != hd);
	CHECK(E.fx[ENG_FX_COLOR].tgt < 0 && E.fx[ENG_FX_F1].tgt < 0);
	printf("  chain order: filter > color != color > filter (%08x / %08x)\n", ha, hb);
}

/* The largest sample step over `blocks` blocks (left channel, slot 1's sine). */
static int dmax_run(int blocks, int *prev)
{
	int dm = 0;

	for (int b = 0; b < blocks; b++) {
		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			int d = abs(out[2 * i] - *prev);

			*prev = out[2 * i];
			dm = d > dm ? d : dm;
		}
	}
	return dm;
}

/* Engage, bypass and an order change (scene overrides) on a sine: no step larger than the
 * held states make themselves.
 */
static void test_chain_clicks(void)
{
	uint8_t plain[48] = {0}, on[48], swap[48], split[48];
	const uint8_t *seq[] = {on, swap, on, split, plain};
	const char *what[] = {"engage", "order change", "order back", "lr4 split", "bypass"};
	int prev, worst = 0;

	rec_make(on, T_FILTER, T_COLOR, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255);
	rec_make(swap, T_COLOR, T_FILTER, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255);
	rec_make(split, T_FILTER, T_COLOR, T_EMPTY, T_EMPTY, 0x3, 1, 2, 128);
	(void)chain_render(plain, 1);
	prev = out[2 * (ENG_BLOCK - 1)];
	int held = dmax_run(50, &prev);

	for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		eng_chain_set(&E, 0, seq[i]);
		int move = dmax_run(40, &prev), after = dmax_run(50, &prev);
		int lim = held > after ? held : after;

		printf("  chain %-12s: step %d moving / %d held\n", what[i], move, lim);
		CHECK(move <= lim + lim / 4 + 20);
		worst = move - lim > worst ? move - lim : worst;
		held = after;
	}
	CHECK(E.underruns == 0 && E.refusals == 0);
}

/* Chain loads in order: at the first load (slots 1-4 in order) and at a switch; a busy or
 * over-budget node stays bypassed with a nack and a refusal event; no instance moves.
 */
static void test_chain_load(void)
{
	uint8_t c0[48], sw[48], ws[48], sp[48], col[48];
	int rows = 0;

	sine_mode = false;
	make_songs();
	rec_make(c0, T_COLOR, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 4, 0, 255);  /* color */
	rec_make(sw, T_SPACE, T_WAH, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255);    /* space, wah */
	rec_make(ws, T_WAH, T_SPACE, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255);    /* wah, space */
	rec_make(sp, T_SPACE, T_FILTER, T_EMPTY, T_EMPTY, 0x3, 4, 0, 255); /* space, filter */
	rec_make(col, T_COLOR, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 4, 0, 255);
	for (int order = 0; order < 2; order++) { /* space, wah / wah, space on slot 2 */
		const int ids[2] = {order ? ENG_FX_WAH : ENG_FX_VERB, order ? ENG_FX_VERB : ENG_FX_WAH};
		const int cost[2] = {eng_cycles[order ? ENG_CY_WAH : ENG_CY_VERB],
				     eng_cycles[order ? ENG_CY_VERB : ENG_CY_WAH]};
		int sum = eng_cycles[ENG_CY_LIMIT] + eng_cycles[ENG_CY_COLOR], want = 0, wnode = -1;
		bool on[2];

		for (int j = 0; j < 2; j++) { /* what in-order admission must give */
			on[j] = sum + cost[j] <= 700;
			sum += on[j] ? cost[j] : 0;
			want += !on[j];
			wnode = on[j] ? wnode : j;
		}
		songs_plain();
		song_chain(0, 0, c0);
		song_chain(0, 1, order ? ws : sw);
		nref = 0;
		setup(0, 65536);
		E.port.trace = p_trace;
		run(2);
		CHECK(E.fx[ENG_FX_COLOR].tgt == 0 && E.slot[0].ninst[0] == ENG_FX_COLOR);
		for (int j = 0; j < 2; j++) {
			CHECK((E.fx[ids[j]].tgt == 1) == on[j]);
		}
		CHECK(nref == want && E.refusals == (uint32_t)want && E.nacks == (uint32_t)want);
		CHECK(want != 1 || (ref_ev[0][0] == 1 && ref_ev[0][1] == wnode));
		CHECK(eng_fx_cycles(&E) == sum && sum <= eng_fx_budget(&E));
		rows++;
	}
	/* switches (take all, roll order 4, 3, 2, 1; 5 voices while the next one fills): slot 2
	 * takes song 2's stem 2 (space, filter) while the spring is busy on slot 1: the space node
	 * is refused, the spring stays; the filter fits. Then slot 1 takes a color.
	 */
	uint8_t spc[48];

	rec_make(spc, T_SPACE, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 4, 0, 255);
	songs_plain();
	song_chain(0, 0, spc);
	song_chain(1, 1, sp);
	song_chain(1, 0, col);
	nref = 0;
	setup(0, 65536);
	E.port.trace = p_trace;
	play_from_start();
	run(20);
	CHECK(E.fx[ENG_FX_VERB].tgt == 0 && nref == 0);
	uint32_t nk = E.nacks;

	cue_next(1);
	take_all(ENG_FWD);
	for (int b = 0; b < 6000 && E.tl[E.voice[E.slot[1].va].tl].song.lba != LBA(1); b++) {
		step();
		CHECK(E.fx[ENG_FX_VERB].tgt == 0); /* never moves */
	}
	run(20);
	CHECK(E.fx[ENG_FX_VERB].tgt == 0 && E.slot[1].ninst[0] < 0);
	CHECK(E.fx[ENG_FX_F2].tgt == 1 && E.slot[1].ninst[1] == ENG_FX_F2);
	CHECK(nref == 1 && ref_ev[0][0] == 1 && ref_ev[0][1] == 0 && E.nacks == nk + 1);
	CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
	for (int b = 0; b < 3000 && E.tl[E.voice[E.slot[0].va].tl].song.lba != LBA(1); b++) {
		step();
	}
	run(20);
	CHECK(E.slot[0].ninst[0] == ENG_FX_COLOR || E.slot[0].ninst[0] == ENG_FX_COLOR2);
	CHECK(E.fx[E.slot[0].ninst[0]].tgt == 0 && nref == 1 && E.underruns == 0);
	CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
	rows++;
	songs_plain();
	printf("  chain load: in order at load (2 orders) and at a switch, refusals nacked + "
	       "logged, no instance moved (%d cases)\n", rows);
}

/* The 2.5 chain table's rows through chain loads: every admitted sum within the budget,
 * every refusal a nack + an event and the node bypassed; the verdicts from the cost table.
 */
static void chain_row(const char *name, bool eight, const uint8_t *recs[4])
{
	uint32_t nk;
	int want = 0;

	if (eight) {
		eight_voices();
	} else {
		setup(0, 65536);
		play_from_start();
		run(20);
	}
	E.port.trace = p_trace;
	nref = 0;
	nk = E.nacks;
	for (int n = 0; n < 4; n++) {
		struct eng_chain c;

		if (!recs[n]) {
			continue;
		}
		eng_chain_parse(recs[n], &c);
		want += __builtin_popcount(c.on & 0xF) + (c.xo || c.blend < 255);
		eng_chain_set(&E, n, recs[n]);
		run(25); /* through the fade */
		CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
	}
	int engaged = 0;

	for (int n = 0; n < 4; n++) {
		for (int k = 0; k < 4; k++) {
			int id = E.slot[n].ninst[k];

			engaged += id >= 0 && E.fx[id].tgt == n;
		}
		engaged += E.slot[n].sc != 0;
	}
	CHECK(engaged + nref == want && E.nacks - nk == (uint32_t)nref);
	printf("  chain row %-44s %4d / %3d: %d engaged, %d refused\n", name, eng_fx_cycles(&E),
	       eng_fx_budget(&E), engaged, nref);
}

static void test_chain_table(void)
{
	uint8_t heavy[48], heavy_lr4[48], filt[48], filt_col[48], fsplit[48], flr4[48], flr2[48],
		fcs_lr2[48], g_lr4[48];

	rec_make(heavy, T_FILTER, T_COLOR, T_WAH, T_SPACE, 0xF, 0, 0, 255);
	rec_make(heavy_lr4, T_FILTER, T_COLOR, T_WAH, T_SPACE, 0xF, 1, 2, 255);
	rec_make(filt, T_FILTER, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 0, 0, 255);
	rec_make(filt_col, T_FILTER, T_COLOR, T_EMPTY, T_EMPTY, 0x3, 0, 0, 255);
	rec_make(fsplit, T_FILTER, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 1, 0, 128);
	rec_make(flr4, T_FILTER, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 1, 2, 255);
	rec_make(flr2, T_FILTER, T_COLOR, T_EMPTY, T_SPACE, 0x1, 1, 1, 255);
	rec_make(fcs_lr2, T_FILTER, T_COLOR, T_SPACE, T_EMPTY, 0x7, 1, 1, 255);
	rec_make(g_lr4, T_WAH, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 0, 2, 255);
	chain_row("4v: 4 x full heavy chain", false,
		  (const uint8_t *[]){heavy, heavy, heavy, heavy});
	chain_row("4v: heavy + lr4 on 1, filters on 2-4, color", false,
		  (const uint8_t *[]){heavy_lr4, filt_col, filt, filt});
	chain_row("4v: filter + blend split on all 4", false,
		  (const uint8_t *[]){fsplit, fsplit, fsplit, fsplit});
	chain_row("4v: filter + lr4 split on all 4", false,
		  (const uint8_t *[]){flr4, flr4, flr4, flr4});
	chain_row("8v: filter > color > echo-verb + lr2, + a filter", true,
		  (const uint8_t *[]){fcs_lr2, filt, NULL, NULL});
	chain_row("8v: auto-wah + lr4, + a filter", true,
		  (const uint8_t *[]){g_lr4, filt, NULL, NULL});
	chain_row("8v: filter + blend split on all 4 + lr4", true,
		  (const uint8_t *[]){fsplit, fsplit, flr2, flr4});
}

/* Chance: a beat repeat on slot 1 with stutter chance 100 % rolls on every 1/16 beat and fires
 * whenever it is free to; at 50 % the same seed gives the same fires and samples, another seed
 * others; at 0 % the RNG still rolls.
 */
static uint32_t chance_run(uint8_t knock, uint32_t seed, uint32_t *fires, uint32_t *rng)
{
	struct eng_cfg c;
	uint32_t h = 2166136261u;

	eng_cfg_default(&c);
	c.seed = seed;
	c.cost[ENG_CY_BREP] = 50; /* (the model is not the subject) */
	setup_cfg(0, &c);
	play_from_start();
	CHECK(eng_fx_latch(&E, ENG_FX_BREP, 0) && eng_fx_knob(&E, ENG_FX_BREP, 7, knock));
	run(2);
	CHECK(E.fx[ENG_FX_BREP].tgt == 0);
	uint32_t f0 = E.fires;
	int64_t m0 = E.M;

	for (int b = 0; b < 1000; b++) {
		step();
		h = hash_out(h);
	}
	*fires = E.fires - f0;
	*rng = E.rng[ENG_ACT_STUTTER];
	CHECK(E.M - m0 == 1000 * ENG_BLOCK);
	return h;
}

static void test_chance(void)
{
	uint32_t fa, fb, fc, ra, rb, rc, rz, f0;
	uint32_t ha = chance_run(255, 7, &fa, &ra);
	uint32_t hx = chance_run(128, 7, &fb, &rb);
	uint32_t hy = chance_run(128, 7, &fc, &rc);
	uint32_t hz;

	CHECK(fa > 8 && fa <= 1000 * ENG_BLOCK / 1500); /* (a stutter running takes no other) */
	CHECK(hx == hy && fb == fc && rb == rc && fb > 4 && fb <= fa);
	hz = chance_run(128, 8, &fc, &rc);
	CHECK(hz != hx && rc != rb);
	(void)chance_run(0, 7, &f0, &rz);
	CHECK(f0 == 0 && rz == rb); /* rolled at 0 % too: the same stream */
	CHECK(ha != hx);
	printf("  chance: 100 %% fires %u / %u steps, 50 %% %u, same seed same samples, rolled at 0 %%\n",
	       fa, 1000 * ENG_BLOCK / 1500, fb);
}

/* ---- pitch + granular (phase 5) ---- */

#define WIN_BLOCKS (FX_GRAIN_LEN / FX_GRAIN_BLK) /* the window: 24,576 samples, 512 blocks */

/* With Track n held: a rocker tap (rwd / fwd). */
static void setup_tap(int k)
{
	key(k, true);
	step();
	key(k, false);
	step();
}

/* The CPU guard's first three events with the band bank on: its ladder's steps, nothing taken. */
static void guard_ladder(void)
{
	uint32_t f = E.cpu_fades, n = E.nacks;

	for (int i = 0; i < 3; i++) {
		eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
		run(14);
	}
	CHECK(E.gr.lad == 3 && E.gr.bon && E.cpu_fades == f && E.nacks == n);
}

/* Granular left the chains and the freeze gesture is gone (the granular mode has both): a chain
 * record's type 3 reads as an empty node and latches nothing, the default chain has no granular
 * node, Track held + rwd / fwd latches and cuts nothing, and the wash macro
 * (role other) is the send to the echo-verb with no grains under it.
 */
static void test_grain_gone(void)
{
	uint8_t a[48];
	struct eng_chain ch;

	songs_plain();
	rec_make(a, T_FILTER, 3, T_EMPTY, T_SPACE, 0x2, 4, 0, 255);
	CHECK(eng_chain_parse(a, &ch) && ch.type[1] == T_EMPTY && ch.type[0] == T_FILTER && ch.type[3] == T_SPACE);
	memset(a, 0, sizeof(a));
	CHECK(!eng_chain_parse(a, &ch) && ch.type[2] == T_EMPTY && ch.type[3] == T_SPACE);
	rec_make(a, T_FILTER, 3, T_EMPTY, T_SPACE, 0x2, 4, 0, 255);
	song_chain(0, 0, a);
	setup(1, 65536);
	play_from_start();
	run(20);
	CHECK(E.fx[ENG_FX_GRAIN].tgt < 0 && E.slot[0].ninst[1] < 0);
	key(ENG_T1, true); /* Track held + rwd / fwd: the stem's half speed / reverse, no freeze */
	step();
	setup_tap(ENG_RWD);
	setup_tap(ENG_RWD);
	key(ENG_T1, false);
	run(20);
	CHECK(E.fx[ENG_FX_GRAIN].tgt < 0 && !E.grain.frozen && !E.slot[0].cut);
	songs_plain();
	setup(0, 65536);
	play_from_start();
	run(20);
	key(ENG_FN, true);
	step();
	fader(2, 900);
	step();
	macro_to(2, 1023);
	CHECK(E.fx[ENG_FX_GRAIN].tgt < 0 && E.fx[ENG_FX_VERB].tgt == ENG_TGT_SEND && E.slot[2].send > 0.0f);
	macro_to(2, 0);
	key(ENG_FN, false);
	run(20);
	int c0 = eng_fx_cycles(&E);

	CHECK(eng_fx_latch(&E, ENG_FX_GRAIN, 0) && E.grain.tex == 0);
	CHECK(eng_fx_cycles(&E) - c0 == E.cfg.cost[ENG_CY_GRAIN]);
	printf("  granular out of the chains: type 3 reads empty, no freeze gesture, the wash is the echo send\n");
}

/* Whammy: the pool of 2 (a chain node takes a free one), a 2nd interval admitted like a latch. */
static void test_grain_admission(void)
{
	uint32_t nk;
	/* whammy */
	uint8_t r[48];

	setup(0, 65536);
	play_from_start();
	run(20);
	int c0 = eng_fx_cycles(&E);

	CHECK(eng_fx_latch(&E, ENG_FX_SHIFT, ENG_TGT_MASTER));
	rec_make(r, T_WHAMMY, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 4, 0, 255);
	eng_chain_set(&E, 0, r);
	run(30);
	CHECK(E.slot[0].ninst[0] == ENG_FX_SHIFT2 && E.fx[ENG_FX_SHIFT2].tgt == 0);
	CHECK(eng_fx_cycles(&E) == c0 + 2 * eng_cycles[ENG_CY_SHIFT]);
	CHECK(eng_fx_knob(&E, ENG_FX_SHIFT, 2, 128)); /* a 2nd interval: +7 */
	CHECK(eng_fx_cycles(&E) == c0 + 2 * eng_cycles[ENG_CY_SHIFT] + eng_cycles[ENG_CY_SHIFT2]);
	nk = E.nacks;
	CHECK(!eng_fx_knob(&E, ENG_FX_SHIFT2, 2, 128) && E.nacks == nk + 1); /* 830 > 700 */
	CHECK(E.fx[ENG_FX_SHIFT2].k[2] == 0.0f);
	run(50);
	CHECK(E.underruns == 0);
	printf("  whammy admission: the shifter pool, a 2nd interval admitted\n");
}

/* Granular chances: freeze at 100 % toggles on every 1/16 step, recapture at 100 % starts a
 * fill on every step; the same seed, the same fires.
 */
static void test_grain_chance(void)
{
	uint32_t f0;

	songs_plain();
	setup(0, 65536);
	play_from_start();
	CHECK(eng_fx_latch(&E, ENG_FX_GRAIN, 0) && eng_fx_knob(&E, ENG_FX_GRAIN, 7, 255)); /* freeze chance */
	run(2);
	CHECK(E.fx[ENG_FX_GRAIN].tgt == 0);
	f0 = E.fires;
	int flips = 0;
	bool was = E.grain.frozen;

	for (int b = 0; b < 1000; b++) {
		step();
		flips += E.grain.frozen != was;
		was = E.grain.frozen;
	}
	CHECK(E.fires - f0 == 1000 * ENG_BLOCK / 1500 && flips == (int)(E.fires - f0));
	CHECK(eng_fx_knob(&E, ENG_FX_GRAIN, 7, 0) && eng_fx_knob(&E, ENG_FX_GRAIN, 6, 255)); /* recapture */
	f0 = E.fires;
	run(100);
	CHECK(E.fires - f0 >= 100 * ENG_BLOCK / 1500 && E.fires - f0 <= 100 * ENG_BLOCK / 1500 + 1 && E.grain.fill > 0);
	printf("  granular chances: freeze toggles / recaptures on every 1/16 step at 100 %%\n");
}

/* Freeze, recapture (master), whammy with a 2nd interval and a bend glide, granular feedback,
 * under a scripted session: the same samples every run and at -O3; pinned like CHAIN_HASH.
 */
#define GRAIN_HASH 0x86d4d464u
/* The same session with every texture field at its top on both granular chains. */
#define GTEX_HASH 0x38134738u

static uint32_t script_grain(uint8_t tex)
{
	uint8_t a[48];
	struct eng_chain ch;
	uint32_t h = 2166136261u;

	songs_plain();
	rec_make(a, T_FILTER, T_EMPTY, T_EMPTY, T_WHAMMY, 0x0, 4, 0, 255);
	eng_chain_parse(a, &ch);
	ch.param[3][2] = 200; /* whammy 2nd interval +12 */
	ch.param[3][3] = 128; /* harmonizer mix */
	eng_chain_pack(&ch, a);
	song_chain(0, 0, a);
	setup(1, 65536);
	play_from_start();
	for (int i = 0; i < 3000; i++) {
		if (i == 100) { /* granular on drums (latched from outside: it left the chains) */
			eng_fx_latch(&E, ENG_FX_GRAIN, 0);
			eng_fx_knob(&E, ENG_FX_GRAIN, 4, 60); /* feedback 0.24 */
			E.grain.tex = tex;
		}
		if (i == 210 || i == 260 || i == 1700) {
			eng_fx_fire(&E, ENG_ACT_FREEZE, 0);
		}
		if (i == 900 || i == 1750) {
			eng_fx_fire(&E, ENG_ACT_RECAP, 0);
		}
		if (i == 1200) {
			eng_fx_latch(&E, ENG_FX_SHIFT, 0);
		}
		if (i >= 1200 && i % 97 == 0) {
			eng_fx_knob(&E, ENG_FX_SHIFT, 0, (uint8_t)(64 + (i * 13) % 128)); /* bends */
		}
		step();
		h = hash_out(h);
	}
	songs_plain();
	return h;
}

static void test_determinism_grain(void)
{
	uint32_t a = script_grain(0), b = script_grain(0), c = script_grain(0xFF), d = script_grain(0xFF);

	CHECK(a == b && c == d && c != a);
	CHECK(a == GRAIN_HASH);
	CHECK(c == GTEX_HASH);
	printf("  determinism (pitch + granular): %08x, textures %08x\n", a, c);
	printf("  determinism (granular texture): %08x\n", c);
}

/* A cut slot gives up its chain's (or macro's) single-instance effects to another slot that
 * asks (it is silent: at once); at the un-cut it asks again: refused while the other holds it,
 * taken back once that one has let go. Not cut: a busy instance never moves.
 */
static void test_cut_release(void)
{
	uint8_t a[48];
	struct eng_inst *x = &E.fx[ENG_FX_WAH];

	songs_plain();
	rec_make(a, T_WAH, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 4, 0, 255);
	song_chain(0, 0, a); /* drums: auto-wah on at start */
	setup(1, 65536);
	play_from_start();
	run(20);
	CHECK(x->tgt == 0 && x->on && x->by == -2);
	uint32_t nk = E.nacks, rf = E.refusals;

	CHECK(!eng_fx_latch(&E, ENG_FX_WAH, 3) && x->tgt == 0 && E.nacks == nk + 1);
	tap(ENG_T1); /* drums cut */
	run(5);
	CHECK(E.slot[0].cut && x->tgt == 0); /* nobody asks: it keeps it */
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, 3) && x->tgt == 3 && E.slot[0].stolen &&
	      E.slot[0].ninst[0] == -1);
	tap(ENG_T1); /* un-cut: asks again, refused */
	run(5);
	CHECK(!E.slot[0].cut && !E.slot[0].stolen && x->tgt == 3 && E.refusals == rf + 1);
	tap(ENG_T1);
	run(5);
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, -1));
	run(20); /* faded out on slot 3: free */
	CHECK(x->tgt < 0);
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, 3) && x->tgt == 3 && !E.slot[0].stolen); /* free: no steal */
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, -1));
	run(20);
	tap(ENG_T1); /* un-cut, nothing was given away: nothing asked */
	run(5);
	CHECK(!E.slot[0].cut && x->tgt < 0);
	tap(ENG_T1);
	run(5);
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, 2) && x->tgt == 2); /* a free instance, slot 0 cut */
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, -1));
	run(20);
	E.slot[0].stolen = true; /* as if given away: the un-cut takes it back, on its node */
	tap(ENG_T1);
	run(5);
	CHECK(x->tgt == 0 && x->by == -2 && E.slot[0].ninst[0] == ENG_FX_WAH && E.underruns == 0);
	songs_plain();
	printf("  cut release: a cut slot's auto-wah to another slot at once; the un-cut asks again\n");
}

/* A song with custom chains (split + LR4, color pool of 2, a spring with chance) under a
 * scripted session: the same samples every run and at -O3. The hash is pinned: it changes
 * only when the DSP, the chain engine or the cost table changes on purpose (then update it
 * here and say why in the commit).
 */
#define CHAIN_HASH 0x4895baedu /* 0.24.0: the echo-verb in the spring's place */

static uint32_t script_chain(void)
{
	uint8_t a[48], b[48], c[48];
	uint32_t h = 2166136261u;
	struct eng_chain ch;

	sine_mode = false;
	make_songs();
	rec_make(a, T_FILTER, T_COLOR, T_EMPTY, T_SPACE, 0xB, 2, 2, 160);
	eng_chain_parse(a, &ch);
	ch.grid[3] = 3;       /* 1/4 beat */
	ch.param[1][1] = 60;  /* some wow: the alignment follows it */
	eng_chain_pack(&ch, a);
	rec_make(b, T_COLOR, T_FILTER, T_EMPTY, T_EMPTY, 0x1, 1, 1, 200);
	rec_make(c, T_WAH, T_EMPTY, T_EMPTY, T_EMPTY, 0x1, 0, 0, 255);
	songs_plain();
	song_chain(0, 0, a);
	song_chain(0, 1, b);
	setup(1, 65536);
	play_from_start();
	key(ENG_FN, true);
	for (int i = 0; i < 3000; i++) {
		if (i % 61 == 0) {
			fader((i / 61) % 4, (i * 37) % 1024);
		}
		if (i == 1200) {
			eng_chain_set(&E, 2, c);
		}
		if (i == 2000) {
			eng_chain_set(&E, 1, a); /* order + split change through the fade */
		}
		step();
		h = hash_out(h);
	}
	key(ENG_FN, false);
	songs_plain();
	return h;
}

static void test_determinism_chain(void)
{
	uint32_t a = script_chain(), b = script_chain();

	CHECK(a == b);
	CHECK(a == CHAIN_HASH);
	printf("  determinism (chains): %08x\n", a);
}

/* ---- chords ---- */

/* Song i's chord sound (type, params[15]) and key; NULL = none (pad, all defaults). */
static void song_chord(int i, const uint8_t *c16, uint8_t key_byte)
{
	uint8_t *h = img + (size_t)i * SLEN * 512;

	h[29] = key_byte;
	if (c16) {
		memcpy(h + 120, c16, 16);
	} else {
		memset(h + 120, 0, 16);
	}
	le32(h + 508, eng_crc32(h, 508));
}

static void setup_chords(uint8_t src, uint8_t hold, uint32_t seed)
{
	struct eng_cfg c;

	eng_cfg_default(&c);
	c.cost[ENG_CY_OVERHEAD] = ENG_CPU_FRAME * c.budget_pct / 100 - 1060; /* setup()'s model */
	c.cost[ENG_CY_VOICE] = c.cost[ENG_CY_RESAMPLE] = c.cost[ENG_CY_XFADE] = c.cost[ENG_CY_CUT] = 90;
	c.chord_src = src;
	c.rocker_hold = hold;
	c.seed = seed;
	setup_cfg(0, &c);
}

/* Playing, the slots silent: only the chord sounds. */
static void chord_start(void)
{
	play_from_start();
	no_thaw();
	faders(0, 0, 0, 0);
	run(10);
}

/* Step until the block that holds master frame m; returns the first nonzero sample's master
 * frame from there (-1 = none within n blocks).
 */
static int64_t onset_from(int64_t m, int n)
{
	while (E.M + ENG_BLOCK <= m) {
		step();
	}
	for (int b = 0; b < n; b++) {
		int64_t m0 = E.M;

		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			if (out[2 * i] != 0) {
				return m0 + i;
			}
		}
	}
	return -1;
}

/* Press at a master frame well between two 1/16 points (past the late window). */
static void between_points(void)
{
	while (E.M % 6000 <= 1600 || E.M % 6000 >= 5000) {
		step();
	}
}

/* A strum: the first tone on the 1/16 point after the press, the rest at the spacing (15 ms),
 * up = lowest first, down = highest first; the strike before it sounds on its point too.
 */
static void test_chord_strum(void)
{
	static const uint8_t pluck[16] = {CH_PLUCK};

	songs_plain();
	song_chord(0, pluck, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	between_points();
	int64_t want = (E.M / 6000 + 1) * 6000;

	key(ENG_T1, true);
	CHECK(onset_from(want, 4) == want); /* the strike, snapped */
	CHECK(E.ch.armed && E.ch.on && E.ch.deg == 1);
	key(ENG_T1, false);
	run(600);
	CHECK(ch_silent(&E.ch.dsp));
	for (int dir = 1; dir >= -1; dir -= 2) {
		int k = dir > 0 ? ENG_FWD : ENG_RWD;

		run(dir > 0 ? 0 : 600);
		between_points();
		want = (E.M / 6000 + 1) * 6000;
		key(k, true);
		int64_t on = onset_from(want, 4);
		uint64_t t_on = E.T - ENG_BLOCK + (uint64_t)(on - (E.M - ENG_BLOCK));
		int ok = E.ch.dsp.nev >= 3;

		CHECK(on == want);
		for (int i = 0; ok && i < 3; i++) { /* the queue: the 3 tones still to come */
			const struct ch_ev *v = &E.ch.dsp.ev[i];

			ok &= v->kind == CH_EV_ON && v->at == t_on + (uint64_t)(i + 1) * 720u &&
			      v->tone == (dir > 0 ? i + 1 : 2 - i);
		}
		CHECK(ok);
		key(k, false);
		printf("  strum %s: first tone on the 1/16 point (+0), spacing 720 frames, %s\n",
		       dir > 0 ? "up" : "down", dir > 0 ? "lowest first" : "highest first");
	}
	key(ENG_FN, false);
	run(400);
	CHECK(!E.ch.on); /* silent: its cost is back */
}

/* Rocker hold in chords mode: the chord sustains until the key-up block, the release starts on
 * that block's first frame (the output differs from a longer hold from its 2nd sample on).
 */
static int16_t sus[2][400 * ENG_BLOCK];
static float sus_e[2]; /* tone 0's envelope after the block before / of the key-up */
static uint8_t sus_st[2];

static void sus_run(int up_at, int16_t *buf)
{
	songs_plain();
	song_chord(0, NULL, 0); /* pad */
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	step();
	key(ENG_T1, false);
	step();
	key(ENG_FWD, true);
	for (int b = 0; b < 400; b++) {
		if (b == up_at) {
			key(ENG_FWD, false);
		}
		step();
		if (b == up_at - 1 || b == up_at) {
			sus_e[b - up_at + 1] = E.ch.dsp.t[0].e;
			sus_st[b - up_at + 1] = E.ch.dsp.t[0].stage;
		}
		for (int i = 0; i < ENG_BLOCK; i++) {
			buf[b * ENG_BLOCK + i] = out[2 * i];
		}
	}
	key(ENG_FN, false);
	run(10);
}

static void test_chord_sustain(void)
{
	int first = -1;

	sus_run(300, sus[0]);
	sus_run(200, sus[1]);
	for (int i = 0; i < 400 * ENG_BLOCK && first < 0; i++) {
		first = sus[0][i] != sus[1][i] ? i : -1;
	}
	CHECK(first > 200 * ENG_BLOCK); /* the same until the key-up block */
	/* the release ran all of that block's 96 frames: it began on its first frame */
	CHECK(sus_st[0] == 2 && sus_st[1] == 3 && sus_e[0] == 1.0f &&
	      sus_e[1] == fx_exp2(-9.965784f / E.ch.dsp.rel * 96.0f));
	printf("  chords mode: sustain to the key-up block, the release from its first frame\n");
}

/* Rocker hold in arpeggiator mode: steps on 1/16 points of the master clock from the first one
 * at or after press + 250 ms, step 2 on; the random pattern the same from the same seed.
 */
static uint32_t arp_run(uint32_t seed, int *grid_ok, int *steps)
{
	static const uint8_t arp[16] = {CH_PLUCK, [9] = 3 | 1 << 2}; /* random, 2 octaves */
	uint32_t h = 2166136261u, step0;
	int64_t press, first = -1, prev = -1;

	songs_plain();
	song_chord(0, arp, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_ARP, seed);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(10);
	key(ENG_T1, false);
	run(200);
	between_points();
	press = E.M;
	key(ENG_RWD, true);
	*grid_ok = 1;
	*steps = 0;
	step();
	step0 = E.ch.astep;
	for (int b = 0; b < 3000; b++) {
		int64_t next = E.ch.anext;
		uint32_t s0 = E.ch.astep;

		step();
		h = hash_out(h);
		if (E.ch.astep != s0 && E.ch.arp) {
			first = first < 0 ? next : first;
			*grid_ok &= next % 6000 == 0 && (prev < 0 || next - prev == 6000);
			*grid_ok &= next >= E.M - ENG_BLOCK && next < E.M; /* in the block that played it */
			prev = next;
			(*steps)++;
		}
	}
	CHECK(step0 == 1 && first >= press + 12000 && first < press + 12000 + 6000);
	key(ENG_RWD, false);
	key(ENG_FN, false);
	run(400);
	CHECK(!E.ch.on);
	return h;
}

static void test_chord_arp(void)
{
	int ok, n, ok2, n2;
	uint32_t a = arp_run(0x2545F491u, &ok, &n), b = arp_run(0x2545F491u, &ok2, &n2);
	uint32_t c = arp_run(0x1234567u, &ok2, &n2);

	CHECK(ok && n >= 40);
	CHECK(a == b);
	CHECK(a != c);
	printf("  arpeggiator: %d steps on 1/16 points from the first >= 250 ms, random the same "
	       "from a seed\n", n);
}

/* A rocker hold's rate and gate (faders 1 / 2) and the ratchet. 120 bpm: a beat is 24,000 frames. */
static void rate_setup(uint8_t hold)
{
	songs_plain();
	song_chord(0, (const uint8_t[16]){CH_PLUCK}, 0);
	setup_chords(ENG_SRC_SONG, hold, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(10);
	key(ENG_T1, false);
	run(200);
}

/* The queued release of tone k: frames after the step at master frame m (-1 = none). */
static int64_t gate_len(int k, int64_t m)
{
	for (int i = 0; i < E.ch.dsp.nev; i++) {
		const struct ch_ev *v = &E.ch.dsp.ev[i];

		if (v->kind == CH_EV_OFF && v->tone == k) {
			return (int64_t)(v->at - E.T) - (m - E.M);
		}
	}
	return -1;
}

static int64_t rate_gate; /* the last step's tone length (its tone's queued release) */

/* Run n blocks of a rocker hold: the steps' master frames into pt (up to max); returns how many. */
static int rate_steps(int n, int64_t *pt, int max)
{
	int got = 0;

	for (int b = 0; b < n; b++) {
		int64_t next = E.ch.anext;
		uint32_t s0 = E.ch.astep;

		step();
		if (E.ch.astep == s0 + 1 && E.ch.arp && got < max) {
			rate_gate = gate_len((int)(s0 % 4u), next);
			pt[got++] = next;
		}
	}
	return got;
}

/* The rocker down, between two 1/16 points (its block is not a step). */
static void rate_hold(int k)
{
	between_points();
	key(k, true);
	step();
}

static void test_chord_rate(void)
{
	static const int pos[6] = {85, 256, 426, 597, 767, 938};       /* the zones' centers */
	static const int stp[6] = {24000, 12000, 8000, 6000, 4000, 3000}; /* 1/4 .. 1/32 */
	int64_t pt[64];
	int n, ok = 1;

	/* each position's division, from where the fader rests at the press: no read under the hold
	 * (a rail that freezes under the rocker) */
	for (int z = 0; z < 6; z++) {
		rate_setup(ENG_HOLD_ARP);
		fader(0, 10);
		run(2);
		CHECK(E.ch.rate == 0); /* inside the pickup: the song's rate */
		fader(0, pos[z]);
		run(100);
		rate_hold(ENG_FWD);
		n = rate_steps(1400, pt, 64);
		CHECK(n >= 4);
		for (int i = 0; i < n; i++) {
			ok &= pt[i] % stp[z] == 0 && (!i || pt[i] - pt[i - 1] == stp[z]);
		}
		key(ENG_FWD, false);
		key(ENG_FN, false);
		run(4);
	}
	CHECK(ok);
	/* an unmoved fader: the song's rate (1/16) and half a step, wherever the fader rests */
	rate_setup(ENG_HOLD_ARP);
	rate_hold(ENG_FWD);
	n = rate_steps(400, pt, 64);
	CHECK(n >= 4 && pt[1] - pt[0] == 6000 && E.ch.rate == 0 && E.ch.gate == 0 && rate_gate == 3000);
	/* live (the rail corrected under the rocker): a new rate from the step after the next one,
	 * on its own grid; macro 1 holds */
	float m0 = E.slot[0].mac.v, m1 = E.slot[1].mac.v;

	fader(0, pos[1]);
	n = rate_steps(700, pt, 64);
	CHECK(n >= 3 && pt[0] % 6000 == 0 && pt[1] - pt[0] == 12000 - pt[0] % 12000 && pt[2] - pt[1] == 12000);
	int64_t last = pt[n - 1];

	fader(0, pos[5]);
	step();
	n = rate_steps(400, pt, 64);
	CHECK(n >= 3 && pt[0] == last + 12000 && pt[1] - pt[0] == 3000 && pt[2] % 3000 == 0);
	/* the gate: fader 2's share of the step, 1/8 .. 255/256 */
	fader(0, pos[3]);
	fader(1, 1023);
	run(130);
	n = rate_steps(70, pt, 64);
	CHECK(n >= 1 && rate_gate == 6000 * 255 / 256);
	fader(1, 512);
	n = rate_steps(70, pt, 64);
	CHECK(n >= 1 && rate_gate == 6000 * 143 / 256);
	fader(1, 0);
	n = rate_steps(70, pt, 64);
	CHECK(n >= 1 && E.ch.gate == 32 && rate_gate == 750);
	CHECK(E.slot[0].mac.v == m0 && E.slot[1].mac.v == m1);
	/* the hold ends: the macros wait where the faders are, no jump; a move picks them up */
	key(ENG_FWD, false);
	run(40);
	fader(0, pos[3] + 10);
	fader(1, 10);
	run(40);
	CHECK(E.slot[0].mac.v == m0 && E.slot[1].mac.v == m1 && E.slot[0].mwait && E.slot[1].mwait);
	fader(0, 900);
	run(100);
	CHECK(!E.slot[0].mwait && fabsf(E.slot[0].mac.v - 900.0f / 1023.0f) < 1e-5f);
	CHECK(E.ch.rate == 8); /* under Function alone the fader is both: the next hold's rate too */
	key(ENG_FN, false);
	run(4);
	/* a frozen rail: a fader moved under the hold reads only after the release. The read is the
	 * next hold's rate, and the macro's new reference (no jump) */
	rate_setup(ENG_HOLD_ARP);
	fader(0, 600);
	run(100);
	m0 = E.slot[0].mac.v;
	CHECK(fabsf(m0 - 600.0f / 1023.0f) < 1e-5f && E.ch.rate == 7);
	key(ENG_RWD, true);
	run(300);
	key(ENG_RWD, false);
	run(14); /* the settle */
	fader(0, pos[0]);
	run(40);
	CHECK(E.slot[0].mac.v == m0 && E.slot[0].mwait && E.ch.rate == 5);
	rate_hold(ENG_RWD);
	n = rate_steps(1400, pt, 64);
	CHECK(n >= 2 && pt[0] % 24000 == 0 && pt[1] - pt[0] == 24000);
	/* Function up first, the rocker still down: macro 1 does not take the fader either */
	fader(0, 300);
	run(4);
	key(ENG_FN, false);
	fader(0, 310);
	run(40);
	CHECK(E.slot[0].mac.v == m0);
	key(ENG_RWD, false);
	run(4);
	/* a tap (a strum) leaves a macro ride alone */
	rate_setup(ENG_HOLD_ARP);
	fader(0, 600);
	run(100);
	tap(ENG_FWD);
	fader(0, 610);
	run(4);
	CHECK(!E.slot[0].mwait && fabsf(E.slot[0].mac.v - 610.0f / 1023.0f) < 1e-5f);
	key(ENG_FN, false);
	run(4);
	printf("  rocker hold: fader 1 = 1/4, 1/8, 1/8T, 1/16, 1/16T, 1/32 on the bar grid from the next "
	       "step, fader 2 = the gate; resting positions count, the macros do not jump after\n");
}

/* Ratchet: every step strikes the whole chord again on its own 4 tones, at fader 1's rate and
 * fader 2's gate; the chord costs what it cost held.
 */
static void test_chord_ratchet(void)
{
	int64_t pt[64];
	uint32_t nz[4];
	int n, ok = 1, steps = 0;

	rate_setup(ENG_HOLD_RATCHET);
	fader(0, 938); /* 1/32 */
	run(100);
	int cy = eng_fx_cycles(&E); /* the held chord (and macro 1's effect) */

	rate_hold(ENG_FWD);
	run(100); /* the strum, before the first step */
	for (int b = 0; b < 1200; b++) {
		for (int k = 0; k < 4; k++) {
			nz[k] = E.ch.dsp.t[k].nz;
		}
		n = rate_steps(1, pt, 1);
		ok &= eng_fx_cycles(&E) == cy && E.ch.dsp.nev <= 12;
		if (n) {
			steps++;
			ok &= pt[0] % 3000 == 0;
			for (int k = 0; k < 4; k++) { /* every string plucked again, its release queued */
				ok &= E.ch.dsp.t[k].nz != nz[k] && gate_len(k, pt[0]) == 1500;
			}
		}
	}
	CHECK(ok && steps >= 36);
	key(ENG_T2, true); /* a degree inside the hold: the next strike plays it */
	run(4);
	uint8_t lo = E.ch.vo[0];

	n = rate_steps(40, pt, 1);
	CHECK(n == 1 && E.ch.deg == 2 && E.ch.dsp.t[0].note == (float)lo);
	key(ENG_T2, false);
	key(ENG_FWD, false);
	key(ENG_FN, false);
	run(600);
	CHECK(!E.ch.on);
	/* the set record: byte 167 = 2 is ratchet, over byte 77 */
	static uint8_t rec[512];

	memcpy(rec, ENG_SET_MAGIC, 8);
	rec[77] = 1 + ENG_HOLD_ARP;
	rec[167] = 2;
	le32(rec + 508, eng_crc32(rec, 508));
	eng_lanes_set(&E, rec);
	CHECK(E.cfg.rocker_hold == ENG_HOLD_RATCHET);
	printf("  ratchet: %d strikes of the 4 tones on 1/32 points, the gate half a step, the cost "
	       "the held chord's\n", steps);
}

/* Bend: 0 at the arm until fader 3 moves; then a glide landing on a 1/16 point >= 30 ms on;
 * 45-55 % exactly 0; stays at the Function release, 0 again at the next arm.
 */
static void test_chord_bend(void)
{
	songs_plain();
	song_chord(0, NULL, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	fader(2, 1023);
	step();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(4);
	CHECK(E.ch.armed && E.ch.dsp.bend == 0.0f);
	fader(2, 1023);
	run(2);
	CHECK(E.ch.dsp.bend == 0.0f); /* not moved */
	fader(2, 900);
	step();
	uint64_t end = E.ch.bend_end, t0 = E.T - ENG_BLOCK;
	int64_t mend = E.M - ENG_BLOCK + (int64_t)(end - t0);

	CHECK(end >= t0 + 1440 && mend % 6000 == 0 && end < t0 + 1440 + 6000);
	while (E.T < end) {
		CHECK(E.ch.dsp.bend <= 2.0f * ((900.0f / 1023.0f) - 0.55f) * (1.0f / 0.45f));
		step();
	}
	step();
	float want = 2.0f * ((900.0f / 1023.0f) - 0.55f) * (1.0f / 0.45f);

	CHECK(fabsf(E.ch.dsp.bend - want) < 1e-5f);
	for (int v = 461; v <= 562; v += 101) { /* 45.1 %, 54.9 % */
		fader(2, v);
		run(2);
		CHECK(E.ch.dsp.bend == 0.0f);
	}
	fader(2, 0);
	run(2);
	CHECK(fabsf(E.ch.dsp.bend + 2.0f) < 1e-5f);
	fader(2, 1023);
	run(2);
	CHECK(fabsf(E.ch.dsp.bend - 2.0f) < 1e-5f);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(20);
	CHECK(fabsf(E.ch.dsp.bend - 2.0f) < 1e-5f); /* stays through the tail */
	key(ENG_FN, true);
	step();
	key(ENG_T2, true);
	run(4);
	CHECK(E.ch.dsp.bend == 0.0f); /* the next arm */
	key(ENG_T2, false);
	key(ENG_FN, false);
	run(10);
	printf("  bend: 0 at the arm until fader 3 moves, glide to a 1/16 point >= 30 ms, dead zone 0, "
	       "stays at the release\n");
}

/* A set record with the chord settings of bytes 169-171 (0 = a set from before them). */
static void chord_set(uint8_t layout, uint8_t replaces, uint8_t f3)
{
	static uint8_t rec[512];

	memset(rec, 0, sizeof(rec));
	memcpy(rec, ENG_SET_MAGIC, 8);
	rec[169] = layout;
	rec[170] = replaces;
	rec[171] = f3;
	le32(rec + 508, eng_crc32(rec, 508));
	eng_lanes_set(&E, rec);
}

static void strike(int k, int blocks)
{
	key(ENG_FN, true);
	step();
	key(k, true);
	run(blocks);
}

static void let_go(int k, int blocks)
{
	key(k, false);
	key(ENG_FN, false);
	run(blocks);
}

/* The chord alone over n blocks (the slots' faders are down): its energy, the largest step
 * between two samples, a hash of the samples.
 */
static double chord_out(int n, int *big, uint32_t *h)
{
	double sum = 0.0;
	static int16_t last;

	while (n--) {
		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			int d = out[2 * i] - last;

			last = out[2 * i];
			sum += (double)out[2 * i] * out[2 * i];
			if (big && (d > *big || -d > *big)) {
				*big = d > 0 ? d : -d;
			}
		}
		if (h) {
			*h = hash_out(*h);
		}
	}
	return sum;
}

/* Set setting `chord fader 3` = filter (byte 171 = 2): fader 3 after a strike is a resonant
 * low-pass on the chord alone, open at the arm until the fader moves, closed at the bottom;
 * the pad untouched plays bit for bit what it plays with bend; no bend; a sweep at the
 * fader's fastest steps no harder than the chord itself; a sound other than the pad costs
 * ENG_CHF_CY more and is refused when that does not fit. Bend (bytes 0, 1): no filter.
 */
static void test_chord_filter(void)
{
	uint32_t hb = 0, hf = 0;
	int cy[2];

	for (int f = 0; f < 2; f++) { /* the pad, fader 3 untouched: bend == filter */
		songs_plain();
		song_chord(0, NULL, 0x87);
		setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
		chord_set(0, 0, f ? 2 : 1);
		CHECK(E.cfg.ch_f3 == (f ? ENG_F3_FILTER : ENG_F3_BEND));
		chord_start();
		strike(ENG_T1, 0);
		CHECK(chord_out(200, NULL, f ? &hf : &hb) > 0.0 && (E.ch.dsp.damp != 0) == f);
		cy[f] = eng_fx_cycles(&E);
		let_go(ENG_T1, 10);
	}
	CHECK(hb == hf && cy[0] == cy[1]); /* the pad's own low-pass: nothing more to pay */
	for (int type = CH_PAD; type <= CH_PLUCK; type += CH_PLUCK - CH_PAD) {
		int flat = 0, sweep = 0;

		songs_plain();
		song_chord(0, (const uint8_t[16]){(uint8_t)type, [3] = type == CH_PLUCK ? 255 : 0}, 0x87);
		setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
		chord_set(0, 0, 2);
		chord_start();
		strike(ENG_T1, 100);
		CHECK(E.ch.dsp.fc == 65535 && E.ch.dsp.damp == 181 && E.ch.dsp.bend == 0.0f);
		fader(2, 1023); /* picked up: still open */
		run(150);
		CHECK(E.ch.dsp.fc == 65535 && !E.ch.bwait);
		double open = chord_out(100, &flat, NULL);

		fader(2, 0); /* the fader's fastest: one read from the top to the bottom */
		(void)chord_out(150, &sweep, NULL);
		CHECK(E.ch.dsp.fc == 0 && E.ch.dsp.damp == 64 && E.ch.dsp.bend == 0.0f);
		double shut = chord_out(100, NULL, NULL);

		CHECK(open > 0.0 && shut < open / 50.0 && sweep <= flat * 3 / 2);
		fader(2, 1023);
		run(150);
		CHECK(E.ch.dsp.fc == 65535 && (type == CH_PLUCK || chord_out(100, NULL, NULL) > open / 4.0));
		CHECK(eng_fx_cycles(&E) - cy[0] ==
		      (type == CH_PAD ? 0 : eng_cycles[ENG_CY_PLUCK] + ENG_CHF_CY - eng_cycles[ENG_CY_PAD]));
		fader(2, 300);
		run(150);
		let_go(ENG_T1, 10);
		CHECK(E.ch.dsp.fc < 30000); /* stays through the tail */
		strike(ENG_T2, 100);
		CHECK(E.ch.bend.v == 1.0f && E.ch.dsp.fc == 65535); /* the next arm: open again */
		let_go(ENG_T2, 2000);
		CHECK(!E.ch.on);
		printf("  chord filter (%s): open %.3g, closed %.3g, largest step %d in the sweep, %d flat\n",
		       type == CH_PAD ? "pad" : "pluck", open, shut, sweep, flat);
	}
	/* the cap: a pluck that fits by less than the filter's cycles is refused with it */
	for (int f = 0; f < 2; f++) {
		songs_plain();
		song_chord(0, (const uint8_t[16]){CH_PLUCK}, 0);
		setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
		chord_set(0, 0, f ? 2 : 1);
		chord_start();
		E.cfg.cost[ENG_CY_PLUCK] = (uint16_t)(eng_fx_budget(&E) - eng_fx_cycles(&E) - ENG_CHF_CY + 1);
		uint32_t n = E.nacks;

		strike(ENG_T1, 10);
		CHECK(E.ch.on == !f && E.nacks == n + (uint32_t)f);
		let_go(ENG_T1, 600);
	}
	songs_plain();
}

/* Color (fader 4) and quality (vol-) re-voice; pairs 1+2 / 3+4 / 2+3 = 5 / 6 / 7. */
static void test_chord_keys(void)
{
	static const struct { int a, b, deg; } pr[3] = {{ENG_T1, ENG_T2, 5}, {ENG_T3, ENG_T4, 6},
							 {ENG_T2, ENG_T3, 7}};

	songs_plain();
	song_chord(0, NULL, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	fader(3, 0);
	step();
	key(ENG_FN, true);
	step();
	for (int i = 0; i < 3; i++) {
		key(pr[i].a, true);
		run(5);
		key(pr[i].b, true);
		run(70);
		CHECK(E.ch.deg == pr[i].deg);
		key(pr[i].a, false);
		key(pr[i].b, false);
		run(5);
	}
	key(ENG_T1, true);
	run(70);
	key(ENG_T1, false);
	CHECK(E.ch.deg == 1);
	fader(3, 600); /* 7th zone */
	run(2);
	CHECK(E.ch.zone == 1 && E.ch.iv[3] == 11);
	fader(3, 680); /* 66.5 %: inside the hysteresis, holds */
	run(2);
	CHECK(E.ch.zone == 1);
	fader(3, 1000);
	run(2);
	CHECK(E.ch.zone == 2);
	key(ENG_VDN, true); /* flip: held = momentary */
	run(2);
	CHECK(E.ch.iv[1] == 3);
	run(200);
	key(ENG_VDN, false);
	run(2);
	CHECK(E.ch.iv[1] == 4);
	key(ENG_VDN, true); /* a tap latches */
	run(2);
	key(ENG_VDN, false);
	run(2);
	CHECK(E.ch.iv[1] == 3);
	key(ENG_T4, true); /* until the next degree */
	run(70);
	CHECK(E.ch.deg == 4 && E.ch.iv[1] == 9);
	key(ENG_T4, false);
	key(ENG_FN, false);
	run(300);
	printf("  pairs 5 / 6 / 7, color zones with hysteresis, vol- flip held / latched\n");
}

/* Set setting `chord layout` = wide (byte 169 = 2): Tracks 1-4 strike degrees 1, 4, 5, 6 and
 * the pairs 1+2 / 3+4 / 2+3 degrees 2 / 3 / 7; a set from before the byte (0), or steps (1):
 * Track n = degree n, the pairs 5 / 6 / 7.
 */
static void test_chord_layout(void)
{
	static const uint8_t one[2][4] = {{1, 2, 3, 4}, {1, 4, 5, 6}};
	static const uint8_t two[2][3] = {{5, 6, 7}, {2, 3, 7}};
	static const uint8_t pk[3][2] = {{ENG_T1, ENG_T2}, {ENG_T3, ENG_T4}, {ENG_T2, ENG_T3}};

	for (int b = 0; b < 3; b++) {
		int w = b == 2;

		songs_plain();
		song_chord(0, (const uint8_t[16]){CH_PLUCK}, 0);
		setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
		chord_set((uint8_t)b, 0, 0);
		CHECK(E.cfg.ch_wide == w);
		chord_start();
		key(ENG_FN, true);
		step();
		for (int k = 0; k < 4; k++) {
			key(ENG_T1 + k, true);
			run(70);
			CHECK(E.ch.deg == one[w][k]);
			key(ENG_T1 + k, false);
			run(10);
		}
		for (int p = 0; p < 3; p++) {
			key(pk[p][0], true);
			run(3);
			key(pk[p][1], true);
			run(70);
			CHECK(E.ch.deg == two[w][p]);
			key(pk[p][0], false);
			key(pk[p][1], false);
			run(10);
		}
		key(ENG_FN, false);
		run(600);
		CHECK(!E.ch.on);
	}
	songs_plain();
	printf("  chord layout: wide = 1 4 5 6 and pairs 2 3 7; steps and an old set = 1 2 3 4, 5 6 7\n");
}

/* A rocker tap under Function: the block its strum fires in; the degree it plays and its
 * direction (the last tone queued: the top one going up).
 */
static void phrase_tap(int k, int deg)
{
	int n = 0;

	run(150); /* the last strum's tones are out */
	key(k, true);
	while (!E.ch.dsp.nev && n++ < 100) {
		step();
	}
	CHECK(E.ch.deg == deg && E.ch.dsp.nev &&
	      E.ch.dsp.ev[E.ch.dsp.nev - 1].tone == (k == ENG_FWD ? 3 : 0));
	run(10);
	key(k, false);
	step();
}

static void phrase_strike(int k)
{
	key(k, true);
	run(40);
	key(k, false);
	run(10);
}

/* The chord phrase: the strikes of one Function hold (the first 8), and each rocker tap strums
 * its next chord (fwd up, rwd down, both step on), from the first after a strike and around at
 * the end; one strike = that chord every tap, as before; a new Function hold = a fresh phrase.
 */
static void test_chord_phrase(void)
{
	songs_plain();
	song_chord(0, (const uint8_t[16]){CH_PLUCK}, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	uint32_t n = E.nacks;

	key(ENG_FN, true);
	step();
	phrase_strike(ENG_T1);
	phrase_strike(ENG_T4);
	phrase_strike(ENG_T2);
	CHECK(E.ch.phn == 3 && E.ch.deg == 2);
	phrase_tap(ENG_FWD, 1); /* the first tap after a strike: step 1 */
	phrase_tap(ENG_RWD, 4);
	phrase_tap(ENG_FWD, 2);
	phrase_tap(ENG_RWD, 1); /* around */
	phrase_tap(ENG_FWD, 4);
	phrase_strike(ENG_T3); /* a strike joins the phrase, and it starts over */
	CHECK(E.ch.phn == 4 && E.ch.deg == 3);
	phrase_tap(ENG_FWD, 1);
	phrase_tap(ENG_FWD, 4);
	phrase_tap(ENG_FWD, 2);
	phrase_tap(ENG_FWD, 3);
	phrase_tap(ENG_FWD, 1);
	key(ENG_T1, true); /* a pair is one chord of the phrase */
	run(3);
	key(ENG_T2, true);
	run(40);
	key(ENG_T1, false);
	key(ENG_T2, false);
	run(10);
	CHECK(E.ch.phn == 5 && E.ch.deg == 5);
	for (int i = 0; i < 4; i++) {
		phrase_tap(ENG_FWD, i == 0 ? 1 : i == 1 ? 4 : i == 2 ? 2 : 3);
	}
	phrase_tap(ENG_RWD, 5);
	for (int i = 0; i < 5; i++) { /* past the 8th: struck, not in the phrase, no nack */
		phrase_strike(ENG_T4);
	}
	CHECK(E.ch.phn == (8 | 0x80) && E.ch.deg == 4 && E.nacks == n);
	for (int i = 0; i < 9; i++) {
		phrase_tap(ENG_FWD, i % 8 == 0 ? 1 : i % 8 == 1 ? 4 : i % 8 == 2 ? 2 : i % 8 == 3 ? 3 : i % 8 == 4 ? 5 : 4);
	}
	key(ENG_FN, false);
	run(600);
	CHECK(!E.ch.on);
	key(ENG_FN, true); /* a new hold: a fresh phrase; one strike = today's taps */
	step();
	phrase_strike(ENG_T2);
	CHECK(E.ch.phn == 1);
	uint8_t vo[4];

	memcpy(vo, E.ch.vo, 4);
	phrase_tap(ENG_FWD, 2);
	phrase_tap(ENG_RWD, 2);
	phrase_tap(ENG_FWD, 2);
	CHECK(!memcmp(vo, E.ch.vo, 4));
	key(ENG_FN, false);
	run(600);
	CHECK(!E.ch.on && E.nacks == n);
	printf("  chord phrase: taps step 1 4 2 around, a strike joins and starts it over, 8 at most, "
	       "a new hold a fresh one\n");
}

/* Function + a rocker key pressed between two 1/16 points, no strike before it in this hold:
 * the chord sounds on the next point, with no double flash; returns its degree.
 */
static int rocker_first(int k)
{
	uint32_t nk = E.nacks;

	key(ENG_FN, true);
	step();
	between_points();
	int64_t want = (E.M / 6000 + 1) * 6000;

	key(k, true);
	CHECK(onset_from(want, 4) == want);
	CHECK(E.ch.armed && E.ch.on && E.nacks == nk);
	return E.ch.deg;
}

static void rocker_done(int k)
{
	key(k, false);
	step();
	key(ENG_FN, false);
	run(600);
	CHECK(ch_silent(&E.ch.dsp));
}

/* A chord set: Function + rocker plays chords with no strike before it. Nothing played yet: chord
 * 1 (a song with no key: of C major); after a phrase: the phrase goes on from where it was. It
 * is never the brake (the set's brake option on) nor a speed step. The press is the one after a
 * strike: a tap strums, a hold arpeggiates by the set. With the tap a voicing walk the first
 * press strums (there is no voicing to move yet) and starts no arpeggio; the next one walks.
 */
static void test_chord_rocker_first(void)
{
	static const uint8_t pluck[16] = {CH_PLUCK};
	uint8_t vo[4];

	songs_plain();
	song_chord(0, pluck, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	E.cfg.fn_brake = true;
	chord_start();
	CHECK(rocker_first(ENG_FWD) == 1 && E.ch.key == 0);
	CHECK(E.ch.dsp.nev >= 3 && E.ch.dsp.ev[0].kind == CH_EV_ON); /* a strum: the tones to come */
	rocker_done(ENG_FWD);
	CHECK(rocker_first(ENG_RWD) == 1); /* rwd held: the chord sustains, no brake */
	run(300);
	CHECK(!E.tape && E.tape_v == 1.0f && E.spd_i == 0 && !ch_silent(&E.ch.dsp));
	rocker_done(ENG_RWD);
	CHECK(E.spd_i == 0);

	key(ENG_FN, true); /* a phrase: chords 2, 3 and one strum (chord 2: the phrase stands at 3) */
	step();
	phrase_strike(ENG_T2);
	phrase_strike(ENG_T3);
	phrase_tap(ENG_FWD, 2);
	key(ENG_FN, false);
	run(600);
	CHECK(rocker_first(ENG_FWD) == 3); /* the next hold: the phrase goes on */
	key(ENG_FWD, false);
	phrase_tap(ENG_RWD, 2); /* ... and around */
	rocker_done(ENG_RWD);
	printf("  chord rocker, no strike: chord 1 first, then the last phrase goes on; no brake, no speed step\n");

	setup_chords(ENG_SRC_SONG, ENG_HOLD_ARP, 0x2545F491u); /* a hold arpeggiates, as after a strike */
	chord_start();
	CHECK(rocker_first(ENG_FWD) == 1 && E.ch.arp == 1);
	run(400);
	CHECK(E.ch.arp == 1 && E.ch.astep > 2 && !ch_silent(&E.ch.dsp));
	rocker_done(ENG_FWD);
	CHECK(!E.ch.arp);

	setup_chords(ENG_SRC_SONG, ENG_HOLD_ARP, 0x2545F491u); /* the tap a voicing walk */
	E.cfg.rk_atap = ENG_RA_INV;
	chord_start();
	CHECK(rocker_first(ENG_FWD) == 1 && !E.ch.arp);
	CHECK(E.ch.dsp.nev >= 3 && E.ch.dsp.ev[0].kind == CH_EV_ON);
	memcpy(vo, E.ch.vo, sizeof(vo));
	key(ENG_FWD, false);
	run(10);
	key(ENG_FWD, true);
	step();
	CHECK(E.ch.vo[3] == vo[0] + 12 && E.ch.vo[0] == vo[1] && !E.ch.arp); /* the walk */
	rocker_done(ENG_FWD);
	printf("  chord rocker, no strike: a hold arpeggiates; a voicing walk strums first, then walks\n");
	CHECK(E.underruns == 0 && P.bad == 0);

	song_chord(0, NULL, 0x87); /* the set's `chord replaces` (as test_chord_replaces): the slot */
	setup_cap(0);              /* drops with the rocker's chord and is back after it */
	E.cfg.cost[ENG_CY_OVERHEAD] += 14;
	chord_set(0, 2, 0);
	chord_start();
	faders(1023, 1023, 1023, 1023);
	run(20);
	strike(ENG_FWD, 70); /* (the stems sound: no onset to find) */
	CHECK(E.ch.xs == 2 && E.slot[2].cut && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	key(ENG_FWD, false);
	key(ENG_FN, false);
	run(1500);
	CHECK(!E.ch.on && !E.slot[2].cut && E.slot[2].mute.v == 1.0f);
}

/* The CPU guard (or a late I2S block) takes a held chord: the double flash, as a refused strike
 * (it used to go silent unannounced, the 4 stems playing); a chord already releasing goes
 * without one.
 */
static void test_chord_guard(void)
{
	songs_plain();
	song_chord(0, NULL, 0x87); /* pad, G minor */
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(70);
	CHECK(E.ch.on && E.ch.gated && !ch_silent(&E.ch.dsp));
	uint32_t n = E.nacks, f = E.cpu_fades;

	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(E.cpu_fades == f + 1 && E.nacks == n + 1 && !E.ch.gated);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU}); /* releasing: no second flash */
	run(2);
	CHECK(E.nacks == n + 1);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(600);
	CHECK(!E.ch.on);
	printf("  guard takes a held chord: nack once; a releasing chord is passed over\n");
}

/* The guard and a chord's release: the held chord is taken (it releases), and while its tail
 * rings (it costs what the held chord did) the next events cut the tail, not the stems (through
 * 0.23.0 the releasing chord was passed over and the four slots were cut one by one while a
 * pad rang out: U1, the log of the 0.23.0 play test).
 */
static void test_guard_chord_tail(void)
{
	songs_plain();
	song_chord(0, NULL, 0x87); /* pad, G minor */
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(70);
	CHECK(E.ch.on && E.ch.gated && !ch_silent(&E.ch.dsp));
	uint32_t n = E.nacks, f = E.cpu_fades;

	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(10);
	CHECK(E.cpu_fades == f + 1 && E.nacks == n + 1 && !E.ch.gated && !ch_silent(&E.ch.dsp));
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU}); /* 20 ms on: the tail goes */
	run(10);
	CHECK(E.cpu_fades == f + 2 && E.nacks == n + 1 && ch_silent(&E.ch.dsp));
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(10);
	for (int i = 0; i < ENG_SLOTS; i++) {
		CHECK(!E.slot[i].cut && E.slot[i].mute.tgt == 1.0f);
	}
	CHECK(E.nacks == n + 1);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(600);
	CHECK(!E.ch.on);
	printf("  guard and a releasing chord: its tail is cut before any stem\n");
}

/* A re-voice while the chord releases (the keys up, then the quality flip): the tones go on
 * releasing. Through 0.23.0 the dip took a releasing tone back up at the retune, with nothing
 * left to let it go: it rang on after Function came up.
 */
static void test_chord_revoice_release(void)
{
	songs_plain();
	song_chord(0, NULL, 0x87); /* pad, G minor */
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T4, true);
	run(150); /* past the 250 ms gate */
	key(ENG_T4, false);
	run(10);
	CHECK(E.ch.on && !E.ch.gated && !ch_silent(&E.ch.dsp)); /* releasing */
	uint8_t iv1 = E.ch.iv[1];

	key(ENG_VDN, true);
	run(20);
	CHECK(E.ch.iv[1] != iv1); /* the flip re-voiced it */
	key(ENG_VDN, false);
	key(ENG_FN, false);
	run(1500);
	CHECK(!E.ch.on && ch_silent(&E.ch.dsp));
	printf("  a re-voice leaves a releasing chord releasing: silent after the keys\n");
}

/* The keys let go while a strum's tones are still to come (a strum waiting on a coarse grid
 * past the tap's gate, the rocker and Function up as it fires): every tone gets its release.
 * Through 0.23.0 only the tones already sounding did, and the rest rang on (seen with a
 * ratchet hold, where a strike under the held rocker sounds nothing itself).
 */
static void test_chord_release_queued(void)
{
	for (int hold = ENG_HOLD_CHORDS; hold <= ENG_HOLD_RATCHET; hold += 2) {
		int n;

		songs_plain();
		song_chord(0, NULL, 0x87); /* pad, G minor */
		setup_chords(ENG_SRC_SONG, (uint8_t)hold, 0x2545F491u);
		E.cfg.snap_grid = ENG_G4;
		chord_start();
		key(ENG_FN, true);
		step();
		key(ENG_T1, true);
		run(10);
		key(ENG_T1, false);
		run(400); /* the strike rang out */
		CHECK(E.ch.armed && ch_silent(&E.ch.dsp));
		/* just past a grid point and its late window: the strum waits most of a beat */
		while (E.M % 24000 < 2000 || E.M % 24000 > 2400) {
			step();
		}
		key(ENG_FWD, true);
		n = 0;
		while (!E.ch.dsp.nev && n++ < 400) {
			step();
		}
		CHECK(E.ch.dsp.nev >= 3 && n > (int)ENG_MS(250)); /* fired: its later tones queued */
		key(ENG_FWD, false);
		key(ENG_FN, false);
		run(3000);
		CHECK(!E.ch.on && ch_silent(&E.ch.dsp));
	}
	printf("  keys up while a strum's tones are still to come: every tone releases\n");
}

/* The pad at its measured cost (the default table): four 1.0x stems of a 48 kHz song leave no
 * room for it, so the strike is refused with the double flash and nothing sounds (at 216 it
 * was admitted and ran over the cap); with a slot cut it fits.
 */
static void test_chord_pad_cap(void)
{
	songs_plain();
	song_chord(0, NULL, 0x87); /* pad, G minor */
	setup_cap(0);
	E.cfg.cost[ENG_CY_OVERHEAD] += 14; /* (the table was measured with the line's history, 14, running) */
	chord_start();
	CHECK(voices_used() == 4 && eng_fx_cycles(&E) + 284 <= eng_fx_budget(&E) &&
	      eng_fx_cycles(&E) + 319 > eng_fx_budget(&E)); /* U1's two cost lines straddle the cap */
	uint32_t n = E.nacks;

	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(70);
	CHECK(E.nacks == n + 1 && !E.ch.on && !E.ch.armed);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(10);
	tap(ENG_T4); /* slot 4 cut */
	run(10);
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(70);
	CHECK(E.nacks == n + 1 && E.ch.on && E.ch.gated && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(600);
	CHECK(!E.ch.on);
	printf("  pad at 320: refused over four 1.0x stems (the cap), admitted with a slot cut\n");
}

/* Set setting `chord replaces` = other: the pad over four 1.0x stems of a 48 kHz song (the
 * default table: refused without it, test_chord_pad_cap) is admitted, because the "other"
 * stem's slot is cut for it (on the strike's grid point, as the chord sounds; counted cut from
 * the admission) and a cut slot's voice is skipped (CUT in the cost table); the slot
 * comes back in phase when the chord ends. A hand's cut is the hand's; a chord refused anyway
 * leaves nothing cut; a harmonizer on that stem cuts nothing; an old set (byte 170 = 0): off.
 */
static void test_rest_skip(void)
{
	int nz = 0, same = 0;

	setup(0, 65536);
	faders(1023, 1023, 1023, 1023);
	run(50);
	for (int b = 0; b < 50; b++) { /* stopped: no voice renders, the output is zeros */
		step();
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			nz += out[i] != 0;
		}
	}
	CHECK(nz == 0 && !E.playing);
	for (int n = 0; n < ENG_SLOTS; n++) {
		CHECK(E.voice[E.slot[n].va].stale);
	}
	play_from_start();
	run(200);
	for (int n = 0; n < ENG_SLOTS; n++) {
		CHECK(!E.voice[E.slot[n].va].stale);
	}
	fader(1, 0); /* a fader at its bottom, its ramp done: skipped as a cut slot is, in phase */
	run(300);
	CHECK(E.slot[1].vol.v == 0.0f && E.voice[E.slot[1].va].stale && !E.voice[E.slot[0].va].stale);
	CHECK(E.voice[E.slot[1].va].ipos == E.voice[E.slot[0].va].ipos && E.voice[E.slot[1].va].frac == E.voice[E.slot[0].va].frac);
	fader(1, 1023);
	run(100);
	CHECK(!E.voice[E.slot[1].va].stale && E.voice[E.slot[1].va].ipos == E.voice[E.slot[0].va].ipos);
	/* the stem back is the stem that never left: the same samples as a run with the fader up
	 * all the way, once its ramp is done
	 */
	static int16_t was[40][2 * ENG_BLOCK];
	uint32_t at = E.blk;

	for (int b = 0; b < 40; b++) {
		step();
		memcpy(was[b], out, sizeof(out));
	}
	setup(0, 65536);
	faders(1023, 1023, 1023, 1023);
	run(100);
	play_from_start();
	while (E.blk < at) {
		step();
	}
	for (int b = 0; b < 40; b++) {
		step();
		same += memcmp(was[b], out, sizeof(out)) == 0;
	}
	CHECK(same == 40);
	printf("  rest: a stopped song and a fader at its bottom render no voice; back in phase, %d of 40 blocks the same\n", same);
}

static void test_chord_replaces(void)
{
	songs_plain();
	song_chord(0, NULL, 0x87); /* pad, G minor */
	setup_cap(0);
	E.cfg.cost[ENG_CY_OVERHEAD] += 14; /* (as test_chord_pad_cap) */
	chord_set(0, 2, 0);
	CHECK(E.cfg.ch_cut == 1);
	chord_start();
	faders(1023, 1023, 1023, 1023); /* (a fader at its bottom is skipped like a cut slot) */
	run(20);
	uint32_t n = E.nacks;
	int full = eng_fx_cycles(&E) + (ENG_CPU_FRAME * E.cfg.budget_pct / 100 - eng_fx_budget(&E));

	CHECK(voices_used() == 4 && E.ch.xs == -1);
	strike(ENG_T1, 70);
	int with = eng_fx_cycles(&E) + (ENG_CPU_FRAME * E.cfg.budget_pct / 100 - eng_fx_budget(&E));

	CHECK(E.nacks == n && E.ch.on && E.ch.gated && E.ch.xs == 2 && E.slot[2].cut &&
	      E.slot[2].mute.v == 0.0f && E.voice[E.slot[2].va].stale &&
	      eng_fx_cycles(&E) <= eng_fx_budget(&E));
	CHECK(with == full - (eng_cycles[ENG_CY_VOICE] - eng_cycles[ENG_CY_CUT]) + eng_cycles[ENG_CY_PAD]);
	for (int i = 0; i < ENG_SLOTS; i++) {
		CHECK(E.slot[i].cut == (i == 2));
	}
	let_go(ENG_T1, 1500);
	CHECK(!E.ch.on && E.ch.xs == -1 && !E.slot[2].cut && E.slot[2].mute.v == 1.0f && !E.gcut &&
	      E.nacks == n);
	run(4);
	CHECK(!E.voice[E.slot[2].va].stale && E.voice[E.slot[2].va].ipos == E.voice[E.slot[0].va].ipos &&
	      E.voice[E.slot[2].va].frac == E.voice[E.slot[0].va].frac); /* in phase */
	/* the slot drops on the strike's grid point, with the chord's first tone, not at the
	 * press: until then it plays, and the model has it cut already (the chord is silent)
	 */
	while (E.M % 6000 < 1500 || E.M % 6000 > 1700) { /* just past a 1/16 and its late window */
		step();
	}
	strike(ENG_T1, 1);
	int waited = 0;

	CHECK(E.ch.on && E.ch.xs == 2 && !E.slot[2].cut && E.slot[2].mute.v == 1.0f && E.npend == 1 &&
	      ch_silent(&E.ch.dsp) && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	while (!E.slot[2].cut && waited++ < 100) {
		CHECK(!E.ch.dsp.t[0].stage && E.slot[2].mute.v == 1.0f);
		step();
	}
	CHECK(waited > 15 && E.slot[2].cut && E.ch.dsp.t[0].stage && !E.npend &&
	      eng_fx_cycles(&E) <= eng_fx_budget(&E));
	let_go(ENG_T1, 1500);
	CHECK(!E.ch.on && !E.slot[2].cut && E.nacks == n);
	/* the hand cut that slot: the chord fits, the cut stays the hand's */
	tap(ENG_T3);
	run(10);
	strike(ENG_T2, 70);
	CHECK(E.ch.on && E.ch.xs == -1 && E.slot[2].cut);
	let_go(ENG_T2, 1500);
	CHECK(!E.ch.on && E.slot[2].cut && E.nacks == n);
	tap(ENG_T3);
	run(10);
	CHECK(!E.slot[2].cut);
	/* a Track key on the slot while the chord's tail rings: the hand's from there */
	strike(ENG_T1, 70);
	let_go(ENG_T1, 10);
	CHECK(E.ch.on && E.ch.xs == 2);
	tap(ENG_T3); /* un-cut: no room under the chord, the double flash; it stays cut */
	CHECK(E.ch.xs == -1 && E.slot[2].cut && E.nacks == n + 1);
	run(1500);
	CHECK(!E.ch.on && E.slot[2].cut);
	tap(ENG_T3);
	run(10);
	CHECK(!E.slot[2].cut && E.nacks == n + 1);
	/* refused anyway (no room even with the slot cut): the double flash, nothing left cut */
	E.cfg.cost[ENG_CY_PAD] = 600;
	strike(ENG_T1, 70);
	CHECK(E.nacks == n + 2 && !E.ch.on && E.ch.xs == -1 && !E.slot[2].cut && E.slot[2].mute.tgt == 1.0f);
	let_go(ENG_T1, 10);
	/* an old set: off, the strike is refused */
	chord_set(0, 0, 0);
	E.cfg.cost[ENG_CY_PAD] = eng_cycles[ENG_CY_PAD];
	CHECK(E.cfg.ch_cut == 0);
	strike(ENG_T1, 70);
	CHECK(E.nacks == n + 3 && !E.ch.on && !E.slot[2].cut);
	let_go(ENG_T1, 10);
	/* a harmonizer whose source is the "other" stem plays that stem: no cut */
	songs_plain();
	song_chord(0, (const uint8_t[16]){CH_HARM, [12] = 1 + 2}, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_set(0, 2, 0);
	chord_start();
	strike(ENG_T1, 70);
	CHECK(E.ch.on && E.ch.csrc == 2 && E.ch.xs == -1 && !E.slot[2].cut);
	let_go(ENG_T1, 10);
	/* ... on another stem: the "other" slot is cut */
	songs_plain();
	song_chord(0, (const uint8_t[16]){CH_HARM}, 0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_set(0, 2, 0);
	chord_start();
	strike(ENG_T1, 70);
	CHECK(E.ch.on && E.ch.csrc == 3 && E.ch.xs == 2 && E.slot[2].cut);
	let_go(ENG_T1, 1500);
	CHECK(!E.ch.on && !E.slot[2].cut);
	songs_plain();
	printf("  chord replaces other: 4 stems %d, the pad over them %d of %d (a cut slot %d, was %d): "
	       "admitted, the slot back in phase\n", full, with, ENG_CPU_FRAME * 85 / 100,
	       eng_cycles[ENG_CY_CUT], eng_cycles[ENG_CY_VOICE]);
}

/* Chord source: track select (Track n, then Function) and last touched (home faders and Track
 * taps only) pick slots, Track n flashes twice; song mode = the role's slot; none = nack.
 */
static void test_chord_source(void)
{
	static const uint8_t harm[16] = {CH_HARM};
	uint32_t n0;

	songs_plain();
	song_chord(0, harm, 0);
	setup_chords(ENG_SRC_TRACK, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	n0 = E.nacks;
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(3);
	CHECK(E.nacks == n0 + 1 && !E.ch.on); /* no source picked yet */
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(3);
	key(ENG_T2, true);
	step();
	key(ENG_FN, true);
	step();
	CHECK(E.ch.src == 1 && E.led[1] == 1023);
	run(45);
	CHECK(E.led[1] == 0);
	run(40);
	CHECK(E.led[1] == 1023);
	key(ENG_FN, false);
	key(ENG_T2, false);
	run(100);
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(5);
	CHECK(E.ch.on && E.ch.csrc == 1 && E.ctap == 1);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(400);

	setup_chords(ENG_SRC_TOUCH, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	fader(2, 300);
	step();
	CHECK(E.ch.src == 2);
	key(ENG_FN, true);
	step();
	fader(0, 600); /* a macro: no */
	step();
	CHECK(E.ch.src == 2);
	key(ENG_FN, false);
	step();
	key(ENG_T4, true); /* a Track tap (cut toggle) */
	step();
	key(ENG_T4, false);
	step();
	CHECK(E.ch.src == 3);

	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(5);
	CHECK(E.ch.on && E.ch.csrc == 3); /* vocals */
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(400);
	printf("  source: track select, last touched (home only), song role; none = nack; Track n "
	       "flashes twice\n");
}

/* The note track: the copies follow the source's confident note, hold it for a beat, then
 * parallel intervals.
 */
static void song_notes(int i)
{
	uint8_t *h = img + (size_t)i * SLEN * 512, *nt = h + 512 * (SLEN - 3);

	memset(nt, 0, 3 * 512);
	memcpy(nt, "SP1LNTK1", 8);
	le32(nt + 8, 512);
	nt[16 + 4 * 3] = 1; /* vocals: block 1, 1 block */
	nt[18 + 4 * 3] = 1;
	for (int k = 0; k < 512; k++) {
		nt[512 + k] = k < 32 ? (uint8_t)(9 | 7 << 4) : 0x0F; /* A, confident, for 4 s */
	}
	le32(h + 492, SLEN - 3);
	h[496] = 3;
	h[497] = 0;
	h[498] = 0x0F;
	le32(h + 508, eng_crc32(h, 508));
}

static void test_chord_notes(void)
{
	static const uint8_t harm[16] = {CH_HARM};

	make_songs();
	song_chord(0, harm, 0);
	song_notes(0);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(50);
	CHECK(E.tl[E.lead].nt.st == 2 && !E.ch.dsp.par && E.ch.dsp.nrel == 9.0f);
	CHECK(E.ch.dsp.t[0].tgt == 3.0f && E.ch.dsp.t[1].tgt == -5.0f && E.ch.dsp.t[2].tgt == -2.0f);
	while (E.M < 32 * 6000 + 720 + 12000) { /* the notes end at 4 s: held for a beat */
		step();
	}
	CHECK(!E.ch.dsp.par);
	while (E.M < 32 * 6000 + 720 + 24000 + 4 * ENG_BLOCK) {
		step();
	}
	CHECK(E.ch.dsp.par && E.ch.dsp.t[1].tgt == 4.0f);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(400);
	make_songs();
	printf("  note track: copies on the note's chord tones, held a beat, then parallel\n");
}

/* The note track through the play modes: the master 6 % over the song (tempo match: the
 * voices resample), the source slot at half speed, and reversed. The source's note is found
 * every time, the copies keep the chord tones (the targets of a 1.0x strike) and the chord key
 * moves by the play ratio exactly (dsp.base, cents).
 */
static void notes_mode(int mode)
{
	static const uint8_t harm[16] = {CH_HARM};
	struct eng_cfg c;

	make_songs();
	song_chord(0, harm, 0);
	song_notes(0);
	eng_cfg_default(&c);
	c.cost[ENG_CY_OVERHEAD] = ENG_CPU_FRAME * c.budget_pct / 100 - 1060; /* setup()'s model */
	c.cost[ENG_CY_VOICE] = c.cost[ENG_CY_RESAMPLE] = c.cost[ENG_CY_XFADE] = c.cost[ENG_CY_CUT] = 90;
	c.chord_src = ENG_SRC_SONG;
	c.seed = 0x2545F491u;
	c.speed_q16 = mode == 1 ? 69468u : 65536u; /* 1.06: 127.2 BPM over the 120 BPM song */
	setup_cfg(0, &c);
	chord_start();
	run(1000); /* 2 s in: the notes run to 4 s */
	if (mode >= 2) { /* Track 4 setup: rwd half speed, fwd reverse */
		key(ENG_T4, true);
		key(mode == 2 ? ENG_RWD : ENG_FWD, true);
		run(30);
		key(mode == 2 ? ENG_RWD : ENG_FWD, false);
		run(50);
		key(ENG_T4, false);
		run(100);
		CHECK(mode == 2 ? E.slot[3].half && !E.slot[3].rev : E.slot[3].rev && !E.slot[3].half);
	}
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(120);
	CHECK(E.tl[E.lead].nt.st == 2 && !E.ch.dsp.par && E.ch.dsp.nrel == 9.0f);
	CHECK(E.ch.dsp.t[0].tgt == 3.0f && E.ch.dsp.t[1].tgt == -5.0f && E.ch.dsp.t[2].tgt == -2.0f);
	if (mode == 1) {
		CHECK(E.tl[E.lead].inc_q != 1ull << 32 &&
		      fabsf(E.ch.dsp.base - 1200.0f * (float)log2((double)E.tl[E.lead].inc_q / 4294967296.0)) < 0.5f);
		CHECK(fabsf(E.ch.dsp.base - 100.88f) < 0.5f); /* 1.06 = +100.88 cents */
	} else {
		CHECK(E.ch.dsp.base == 0.0f);
	}
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(400);
	make_songs();
}

static void test_chord_notes_modes(void)
{
	for (int m = 1; m <= 3; m++) {
		notes_mode(m);
	}
	printf("  note track: copies on chord tones at 1.06x (key + 100.88 cents), half speed, "
	       "reverse\n");
}

/* The studio's song (vectors/song.bin: the studio's JS packer and the Python mirror make these
 * bytes): bass + vocals, pre-stretched to 120 BPM, key f# minor by hand, a stem harmonizer with
 * settings, a chain per stem, a note track at -7 cents. The engine decodes every field; as the
 * lead at its stretch tempo it plays at ratio 1.0 and the chord key is the stored key; the
 * harmonizer reads the vocals' notes.
 */
static void test_studio_song(const char *dir)
{
	static const uint8_t c0[] = {T_FILTER, T_COLOR, T_WAH, T_SPACE};
	char path[512];
	struct eng_song s;
	struct eng_chain c;
	uint8_t rec[48];
	uint32_t blocks;
	FILE *f;

	snprintf(path, sizeof(path), "%s/song.bin", dir);
	f = fopen(path, "rb");
	CHECK(f != NULL);
	if (!f) {
		return;
	}
	memset(img, 0, (size_t)SLEN * 512);
	blocks = (uint32_t)(fread(img, 1, (size_t)SLEN * 512, f) / 512);
	fclose(f);
	CHECK(eng_song_parse(img, LBA0, blocks, &s) == 0);
	CHECK(s.bpm == 120u << 16 && s.downbeat == 1234 && s.beats_per_bar == 4 && s.cue == 1);
	CHECK(s.tflags == 0x19 && s.key == (6 | 0x80)); /* grid, key by hand, pre-stretched */
	CHECK(s.chord[0] == CH_HARM && s.chord[1] == 40 && s.chord[1 + 6] == 12 &&
	      s.chord[1 + 11] == 4 && s.chord[1 + 13] == 5 && s.chord[1 + 14] == 5);
	CHECK(s.notes == 73 && s.notes_len == 3 && s.notes_bits == 0x03);
	CHECK(s.stem[0].role == 1 && s.stem[1].role == 3 && s.stem[1].lba == LBA0 + 37 &&
	      s.stem[2].blocks == 0);
	CHECK(eng_chain_parse(s.stem[0].chain, &c) && memcmp(c.type, c0, 4) == 0 && c.on == 0x1 &&
	      c.split == 2 && c.xo == 1 && c.xf == 128 && c.blend == 180 && c.capture == 5 &&
	      c.grid[3] == 4 && c.param[2][0] == 50 && c.param[3][8] == 78 && c.tag == 0x1D0F);
	eng_chain_pack(&c, rec);
	CHECK(memcmp(rec, s.stem[0].chain, 48) == 0);
	CHECK(eng_chain_parse(s.stem[1].chain, &c) && c.type[0] == T_WHAMMY && c.type[1] == T_WAH &&
	      c.on == 0 && c.split == 4 && !c.xo && c.grid[1] == 5 && c.param[1][0] == 110);
	eng_chain_pack(&c, rec);
	CHECK(memcmp(rec, s.stem[1].chain, 48) == 0);
	CHECK(!eng_chain_parse(s.stem[2].chain, &c)); /* no stem: the default chain */

	items[0].blocks = blocks;
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(120); /* the strike lands on the 1/16 at 7,234, the windows load */
	const struct eng_tl *t = &E.tl[E.lead];

	CHECK(t->inc_q == (uint64_t)1 << 32); /* ratio 1.0 */
	CHECK(t->nt.st == 2 && t->nt.tune == -7 && t->nt.at[0] == 1 && t->nt.len[0] == 1 &&
	      t->nt.at[1] == 2 && t->nt.len[1] == 1);
	CHECK(near(E.ch.dsp.base, -7.0f) && E.ch.key == (6 | 0x80)); /* the stored key, its tuning */
	CHECK(!E.ch.dsp.par && E.ch.dsp.nrel == 3.0f); /* a (pitch class 9) over f# */
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(100);
	make_songs();
	items[0].blocks = SLEN;
	printf("  studio song: header, chains, chord sound and note track decode; ratio 1.0, "
	       "stored key\n");
}

/* A jam: strikes, pairs, strums, holds, bends, color, quality and source changes on the stem
 * harmonizer: the same samples every run and at -O3 (pinned: update with the DSP on purpose).
 */
#define CHORD_HASH 0x95476a4bu /* echo out gone (the script's Function + fwd) */

static uint32_t script_chords(void)
{
	static const uint8_t harm[16] = {CH_HARM, [7] = 10};
	uint32_t h = 2166136261u;

	songs_plain();
	song_chord(0, harm, 0);
	setup_chords(ENG_SRC_TOUCH, ENG_HOLD_ARP, 0x2545F491u);
	play_from_start();
	for (int i = 0; i < 3000; i++) {
		int t = i % 600;

		if (t == 10) {
			fader(i / 600 % 4, 700 + i % 200); /* last touched */
		}
		if (t == 20) {
			key(ENG_FN, true);
		}
		if (t == 30 || t == 200) {
			key(t == 30 ? ENG_T1 : ENG_T3, true);
		}
		if (t == 35) {
			key(ENG_T2, true); /* the pair: 5 */
		}
		if (t == 100 || t == 260) {
			key(ENG_T1, false);
			key(ENG_T2, false);
			key(ENG_T3, false);
		}
		if (t == 120 || t == 300) {
			key(t == 120 ? ENG_FWD : ENG_RWD, true);
		}
		if (t == 125 || t == 480) {
			key(ENG_FWD, false);
			key(ENG_RWD, false);
		}
		if (t >= 130 && t < 400 && t % 23 == 0) {
			fader(2, (i * 37) % 1024); /* bends */
		}
		if (t == 210) {
			fader(3, 800); /* color */
		}
		if (t == 220) {
			key(ENG_VDN, true);
		}
		if (t == 223) {
			key(ENG_VDN, false);
		}
		if (t == 500) {
			key(ENG_FN, false);
		}
		step();
		h = hash_out(h);
	}
	songs_plain();
	return h;
}

static void test_determinism_chords(void)
{
	uint32_t a = script_chords(), b = script_chords();

	CHECK(a == b);
	CHECK(CHORD_HASH == 0u || a == CHORD_HASH);
	printf("  determinism (chords): %08x\n", a);
}

/* ---- phase 6b: modulation lanes, the draw context ---- */

static uint8_t setrec[512];

static void set_lane(int i, const uint8_t *r)
{
	memcpy(setrec + 8 + ENG_LANE_REC * i, r, ENG_LANE_REC);
}

static const uint8_t *set_seal(void)
{
	memcpy(setrec, ENG_SET_MAGIC, 8);
	le32(setrec + 508, eng_crc32(setrec, 508));
	return setrec;
}

#define LANE(src, rate, depth, bind, slot, node, prm, p1, p2, p3, p4, morph, f2, f3, f4)   \
	((const uint8_t[ENG_LANE_REC]){src, rate, (uint8_t)(depth), bind, slot, node, prm, p1, p2, \
				       p3, p4, morph, f2, f3, f4, 0})

/* The record: parse, defaults, validity, the cost model, refusal, the device draws record. */
static void test_lane_record(void)
{
	uint8_t d[ENG_DRAWS];
	int c0, c1;

	setup_cap(0);
	c0 = eng_fx_cycles(&E);
	memset(setrec, 0, sizeof(setrec));
	for (int i = 0; i < 4; i++) { /* follower on slot i + 1, all slots' volume, depth -1/2 */
		set_lane(i, LANE(ENG_LS_FOLLOW, 0, -4, ENG_LB_VOL, 4, 0, 0, 0, 0, 0, 0, 0,
				 (uint8_t)(i * 52 + 10), 0, 100));
	}
	eng_lanes_set(&E, set_seal());
	c1 = eng_fx_cycles(&E);
	CHECK(E.fmask == 15 && E.lane[0].on && E.lane[3].on && E.set_id == eng_crc32(setrec, 508));
	CHECK(c1 - c0 == 32 && c1 - c0 <= 45); /* 4 x (2 + 3) + 4 followers x 3 */
	printf("  lanes: 4 all-slots lanes following 4 slots = %d cycles/frame (the model)\n", c1 - c0);
	setrec[100] ^= 1; /* a bad crc: the defaults, unbound */
	eng_lanes_set(&E, setrec);
	CHECK(E.set_id == 0 && E.fmask == 0 && !E.lane[0].on && E.lane[2].rec[0] == ENG_LS_SHAPE);
	CHECK(eng_fx_cycles(&E) == c0);
	memset(setrec, 0, sizeof(setrec)); /* not valid: depth 0, 9; all slots on a node */
	set_lane(0, LANE(ENG_LS_SHAPE, 2, 0, ENG_LB_VOL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	set_lane(1, LANE(ENG_LS_SHAPE, 2, 9, ENG_LB_VOL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	set_lane(2, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_NODE, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	set_lane(3, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_VOL, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	eng_lanes_set(&E, set_seal());
	CHECK(!E.lane[0].on && !E.lane[1].on && !E.lane[2].on && E.lane[3].on);
	/* no room: refused like a latch (nack), the rest still admitted in order */
	uint32_t rf = E.refusals;

	E.cfg.cost[ENG_CY_LANE] = (uint16_t)(eng_fx_budget(&E) - c0 + 1);
	eng_lanes_set(&E, setrec);
	CHECK(!E.lane[3].on && E.refusals == rf + 1 && E.flash_nack > E.blk);
	E.cfg.cost[ENG_CY_LANE] = 2;
	/* the draws: only for the same set */
	eng_lanes_set(&E, NULL);
	E.lane[2].rec[7] = 77;
	E.lane[2].rec[1] = 5;
	E.draw.drawn = 4;
	eng_draws_pack(&E, d);
	eng_lanes_set(&E, NULL);
	CHECK(E.lane[2].rec[7] == 0 && E.draw.drawn == 0);
	CHECK(eng_draws_load(&E, d, sizeof(d)) && E.lane[2].rec[7] == 77 && E.lane[2].rec[1] == 5);
	CHECK(E.lane[1].rec[7] == 0 && E.draw.drawn == 4);
	eng_lanes_set(&E, setrec); /* another set: not applied */
	CHECK(!eng_draws_load(&E, d, sizeof(d)) && E.lane[2].rec[7] == 0);
	eng_lanes_set(&E, NULL);
	d[9] ^= 1;
	CHECK(!eng_draws_load(&E, d, sizeof(d)));
}

/* 30 min at 120 BPM with the master loop on: a 1-bar and a 1/32-triplet step lane give the
 * exact segment of the bar-line phase on every block, and p1 on every bar line.
 */
static void test_lane_phase(void)
{
	int bad = 0, bars = 0;

	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_VOL, 1, 0, 0, 10, 80, 160, 240, 0, 0, 0, 0));
	set_lane(1, LANE(ENG_LS_SHAPE, 15, 8, ENG_LB_VOL, 2, 0, 0, 10, 80, 160, 240, 0, 0, 0, 0));
	setup(0, 65536);
	eng_lanes_set(&E, set_seal());
	play_from_start();
	for (int k = ENG_T1; k <= ENG_T4; k++) {
		tap(k); /* cut: the voices idle, the clock runs */
	}
	tap(ENG_PLAY); /* a latched 1-beat loop: the songs never end */
	CHECK(E.loop_on && E.beat_q == (uint64_t)24000 << 32);
	int64_t org = E.g0_q - (int64_t)E.g0_k * (int64_t)E.beat_q;

	for (int b = 0; b < 30 * 60 * 500; b++) {
		int64_t m = E.M; /* the block's first frame: its lanes ran on it */

		step();
		for (int i = 0; i < 2; i++) {
			int64_t per = i ? (int64_t)(E.beat_q / 8 / 3 * 2) : (int64_t)(E.beat_q * 4);
			int64_t x = (int64_t)((uint64_t)m << 32) - org, r = x % per;
			int seg = (int)(r * 4 / per);
			int64_t edge = r * 4 - seg * per; /* distance past the segment start, x 4 */
			float want = (float)E.lane[i].rec[7 + seg] * (1.0f / 255.0f);

			if (E.lane[i].v != want && edge > (4ll << 32) && per - edge > (4ll << 32)) {
				bad++;
			}
			if (m % 96000 == 0 && E.lane[i].v != E.lane[i].rec[7] * (1.0f / 255.0f)) {
				bad++;
			}
		}
		bars += m % 96000 == 0;
	}
	CHECK(bad == 0 && bars == 30 * 30 && E.playing);
	printf("  lanes: phase bar-locked over 30 min (%d bars, %d off)\n", bars, bad);
}

/* A stepped lane on slot volume: the gain moves over a block, never in a step. */
static void test_lane_zipper(void)
{
	bool sm = sine_mode;
	int maxd[2] = {0, 0}, moves = 0;

	sine_mode = true;
	make_songs();
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 6, -8, ENG_LB_VOL, 0, 0, 0, 255, 0, 255, 0, 0, 0, 0, 0));
	set_seal();
	for (int pass = 0; pass < 2; pass++) {
		setup(0, 65536);
		if (pass) {
			eng_lanes_set(&E, setrec);
		}
		faders(1023, 0, 0, 0);
		run(300);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		run(20);
		int prev = out[2 * (ENG_BLOCK - 1)];
		float tg = E.slot[0].lvol.tgt;

		for (int b = 0; b < 3000; b++) {
			step();
			for (int i = 0; i < ENG_BLOCK; i++) {
				int dl = out[2 * i] - prev;

				maxd[pass] = dl < 0 ? (-dl > maxd[pass] ? -dl : maxd[pass]) : dl > maxd[pass] ? dl : maxd[pass];
				prev = out[2 * i];
			}
			moves += E.slot[0].lvol.tgt != tg && (E.slot[0].lvol.tgt - tg > 0.9f || tg - E.slot[0].lvol.tgt > 0.9f);
			tg = E.slot[0].lvol.tgt;
		}
	}
	CHECK(moves > 100 && maxd[1] <= maxd[0] + 60);
	printf("  lanes: stepped volume lane, largest sample step %d (dry %d), %d jumps ramped\n",
	       maxd[1], maxd[0], moves);
	sine_mode = sm;
	make_songs();
}

/* A follower on slot 1 (kicks) bound to all slots' volume, depth -1/2: slots 2-4 duck within
 * 1 block of each kick and are back before the next; slot 1 never moves, bit for bit. One
 * transient per kick.
 */
static void test_lane_follower(void)
{
	bool sm = sine_mode;
	uint32_t h[2] = {2166136261u, 2166136261u};
	int kicks = 0, late = 0, held = 0, moved = 0, trig = 0;

	sine_mode = false;
	kick_mode = true;
	make_songs();
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_FOLLOW, 0, -4, ENG_LB_VOL, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 60));
	set_seal();
	for (int pass = 0; pass < 2; pass++) { /* slot 1 alone: dry = with the lane */
		setup(0, 65536);
		if (pass) {
			eng_lanes_set(&E, setrec);
		}
		faders(1023, 0, 0, 0);
		run(300);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		for (int b = 0; b < 3000; b++) {
			step();
			h[pass] = hash_out(h[pass]);
		}
	}
	CHECK(h[0] == h[1]);
	setup(0, 65536);
	eng_lanes_set(&E, setrec);
	play_from_start();
	for (int b = 0; b < 25 * 500; b++) {
		int64_t m = E.M;
		bool before = E.slot[1].lvol.v > -0.02f && E.slot[3].lvol.v > -0.02f;

		step();
		trig += E.fol[0].trig;
		moved += E.slot[0].lvol.v != 0.0f || E.slot[0].lvol.tgt != 0.0f;
		if (m % 24000 == 0 && m > 0) { /* this block held the kick's onset */
			kicks++;
			held += before;
			step(); /* the next one ducks */
			trig += E.fol[0].trig;
			for (int n = 1; n < 4; n++) {
				late += E.slot[n].lvol.v > -0.1f;
			}
		}
	}
	CHECK(kicks >= 45 && late == 0 && held == kicks && moved == 0 && trig == kicks + 1);
	printf("  lanes: follower duck on %d kicks, late %d, slot 1 moved %d, transients %d\n", kicks,
	       late, moved, trig);
	kick_mode = false;
	sine_mode = sm;
	make_songs();
}

/* Random (steps, the seed), envelope (one attack per grid step), the macro, a node param,
 * DJ, send and blend bindings.
 */
static uint32_t random_run(uint32_t seed)
{
	struct eng_cfg c;
	uint32_t h = 2166136261u;
	float v = -1.0f;
	int changes = 0;

	eng_cfg_default(&c);
	c.seed = seed;
	setup_cfg(0, &c);
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_RANDOM, 6, 8, ENG_LB_VOL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	eng_lanes_set(&E, set_seal());
	play_from_start();
	for (int b = 0; b < 3000; b++) {
		step();
		int64_t m = E.M - ENG_BLOCK; /* the block's first frame */

		if (E.lane[0].v != v) { /* sample and hold: only on a 1/16 step */
			changes++;
			CHECK(v < 0.0f || m / 6000 != (m - ENG_BLOCK) / 6000);
		}
		v = E.lane[0].v;
		memcpy(&h, &v, 4);
		h = h * 16777619u ^ (uint32_t)b;
	}
	CHECK(changes > 40 && changes <= 49);
	return h;
}

static void test_lane_sources(void)
{
	uint32_t a = random_run(1), b = random_run(1), c = random_run(2);
	int attacks = 0;
	uint8_t est = 0;

	CHECK(a == b && a != c);
	/* envelope on the 1/4 grid: one attack per beat */
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_ENV, 4, 8, ENG_LB_VOL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 20, 60));
	setup(0, 65536);
	eng_lanes_set(&E, set_seal());
	play_from_start();
	for (int i = 0; i < 2500; i++) { /* 5 s = 10 beats */
		step();
		attacks += E.lane[0].est == 1 && est != 1;
		est = E.lane[0].est;
	}
	CHECK(attacks == 10);
	/* bindings: macro, color wow (node 2 of the default chain), DJ, send, blend */
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_MACRO, 0, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0));
	set_lane(1, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_NODE, 1, 1, 1, 255, 255, 255, 255, 0, 0, 0, 0));
	set_lane(2, LANE(ENG_LS_SHAPE, 2, -8, ENG_LB_DJ, 2, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0));
	set_lane(3, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_SEND, 3, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0));
	setup(0, 65536);
	play_from_start();
	run(10);
	int c0 = eng_fx_cycles(&E);

	eng_lanes_set(&E, set_seal());
	CHECK(E.lane[0].on && E.lane[1].on && E.lane[2].on && E.lane[3].on);
	CHECK(E.fx[ENG_FX_F3].tgt == 2 && E.fx[ENG_FX_VERB].tgt == ENG_TGT_SEND);
	CHECK(eng_fx_latch(&E, ENG_FX_COLOR, 1));
	run(20);
	CHECK(E.slot[0].mout && E.nlk == 1 && E.lk[0].id == ENG_FX_COLOR && E.lk[0].p == 1);
	CHECK(E.color[0].wow == (E.fx[ENG_FX_COLOR].k[1] + 0.5f > 1.0f ? 1.0f : E.fx[ENG_FX_COLOR].k[1] + 0.5f));
	CHECK(E.slot[2].dj == -1.0f && E.slot[3].send == 0.5f);
	CHECK(eng_fx_cycles(&E) > c0);
	/* blend on a slot without a split: the lane charges the split */
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 2, -8, ENG_LB_BLEND, 1, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0));
	setup(0, 65536);
	c0 = eng_fx_cycles(&E);
	eng_lanes_set(&E, set_seal());
	run(5);
	CHECK(eng_fx_cycles(&E) - c0 == 2 + E.cfg.cost[ENG_CY_BLEND] && E.slot[1].blend == 0.5f);
}

/* Function tap, then press within 300 ms: draw. */
static void draw_in(void)
{
	key(ENG_FN, true);
	run(20);
	key(ENG_FN, false);
	run(50);
	key(ENG_FN, true);
	step();
}

static uint16_t duty01(float b)
{
	return (uint16_t)(b * b * 1023.0f + 0.5f);
}

/* Draw: points absolute (held until moved, then landed), lane select, rate, morph, tap tempo,
 * LEDs, the edit count for the save; no power-off while held; leaving keeps the shape.
 */
static void test_draw(void)
{
	setup(0, 65536);
	faders(500, 500, 500, 500);
	run(50);
	draw_in();
	CHECK(E.draw.on && E.draw.sel == 0 && E.ctx == 1);
	run(2);
	CHECK(E.led[7] == 0 && E.led[0] == 0); /* the sweep starts */
	run(76);
	CHECK(E.led[0] == duty01(0.0f) && E.led[3] == duty01(1.0f) && E.led[1] == duty01(85.0f / 255.0f));
	fader(0, 501); /* inside the deadband: held */
	run(5);
	CHECK(E.lane[0].rec[7] == 0);
	fader(0, 900);
	run(80);
	CHECK(E.lane[0].rec[7] == (uint8_t)(900.0f / 1023.0f * 255.0f + 0.5f));
	tap(ENG_T2);
	run(5);
	CHECK(E.draw.sel == 1 && E.lane[1].rec[7] == 0); /* fader 1 at 900: held */
	uint8_t r = E.lane[1].rec[1];

	tap(ENG_FWD);
	CHECK((E.lane[1].rec[1] & 7) == (r & 7) + 1 && E.led[(r & 7) + 1] == 1023 && E.led[0] == 0);
	tap(ENG_RWD);
	tap(ENG_RWD);
	CHECK((E.lane[1].rec[1] & 7) == (r & 7) - 1);
	key(ENG_VDN, true);
	run(3);
	key(ENG_VDN, false);
	step();
	CHECK(E.lane[1].rec[11] == 0); /* smooth -> step */
	for (int i = 0; i < 4; i++) { /* taps 400 ms apart: 150 BPM */
		key(ENG_VUP, true);
		run(3);
		key(ENG_VUP, false);
		run(197);
	}
	CHECK(E.tap_bpm == 150u << 16 && E.bpm == 150u << 16);
	CHECK(E.draw.seq == 0);
	key(ENG_FN, false);
	step();
	CHECK(!E.draw.on && E.draw.seq == 1 && E.draw.drawn == 3 && E.lane[1].rec[11] == 0);
	draw_in(); /* held 4.5 s while stopped: no power-off; no edit, no save */
	run(ENG_MS(4500));
	key(ENG_FN, false);
	step();
	CHECK(P.offs == 0 && E.draw.seq == 1 && E.bpm == 150u << 16);
}

/* Draw only from a clean tap then a press within 300 ms: never from a throw (1,000 random
 * traces of Function presses with a fader move each, at random times), nor a long tap, a late
 * press or a fader move between.
 */
static void test_draw_throws(void)
{
	uint32_t x = 12345u;
	int on = 0;
	uint16_t fv[4] = {500, 500, 500, 500};

	setup(0, 65536);
	faders(500, 500, 500, 500);
	run(10);
	for (int t = 0; t < 1000; t++) {
		for (int p = 0; p < 6; p++) {
			int gap, hold, at, n;

			x ^= x << 13, x ^= x >> 17, x ^= x << 5;
			gap = 1 + (int)(x % 150u);
			hold = 1 + (int)(x >> 8) % 120;
			at = (int)(x >> 16) % hold;
			n = (int)(x >> 28) & 3;
			for (int b = 0; b < gap; b++) {
				on += E.draw.on;
				step();
			}
			key(ENG_FN, true);
			for (int b = 0; b < hold; b++) {
				if (b == at) { /* the throw: a fader move past the deadband */
					fv[n] = (uint16_t)((fv[n] + 8 + (x >> 4) % 500u) % 1024u);
					fader(n, fv[n]);
				}
				on += E.draw.on;
				step();
			}
			key(ENG_FN, false);
		}
	}
	CHECK(on == 0);
	/* the controls: clean tap + press = draw; long tap, late press, fader between = not */
	run(200);
	draw_in();
	CHECK(E.draw.on);
	key(ENG_FN, false);
	run(200);
	key(ENG_FN, true); /* a 520 ms tap */
	run(260);
	key(ENG_FN, false);
	run(10);
	key(ENG_FN, true);
	step();
	CHECK(!E.draw.on);
	key(ENG_FN, false);
	run(300);
	tap(ENG_FN); /* pressed again 520 ms later */
	run(260);
	key(ENG_FN, true);
	step();
	CHECK(!E.draw.on);
	key(ENG_FN, false);
	run(300);
	tap(ENG_FN); /* a fader moved between */
	fader(2, 900);
	run(10);
	key(ENG_FN, true);
	step();
	CHECK(!E.draw.on);
	key(ENG_FN, false);
	run(200);
	printf("  draw: 1,000 random throw traces, never armed\n");
}

/* The vol pair held 1 s stops, wherever it decodes (the engine sees both keys only then); with
 * cfg.pair and no key routing, Function + Play held does not stop any more.
 */
static void test_pair_stop(void)
{
	for (int c = 0; c < 3; c++) { /* the pair off (the default); on; on with a key routing */
		setup(1, 65536);
		E.cfg.pair = c > 0;
		E.cfg.vroute = c == 2 ? ENG_VR_NO_UP : ENG_VR_STOCK;
		run(10);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		run(100);
		key(ENG_FN, true);
		key(ENG_PLAY, true);
		run(ENG_MS(900));
		CHECK(E.playing && (E.stop_at != 0) == (c != 1));
		run(ENG_MS(600));
		CHECK(E.playing == (c == 1)); /* Function + Play held: the stop unless the pair is */
		key(ENG_PLAY, false);
		key(ENG_FN, false);
		run(200);
		CHECK(E.jam.mode == ENG_JAM_IDLE && !E.snb.st && E.nacks == 0); /* a hold, not a tap */
		if (c != 1) {
			continue;
		}
		uint8_t mv = E.mvol;

		key(ENG_VDN, true);
		run(5);
		key(ENG_VUP, true); /* the pair */
		run(ENG_MS(500));
		CHECK(E.playing && E.led[4] == 1023 && E.led[5] == 1023 && E.led[7] == 0); /* fills */
		key(ENG_VUP, false); /* let go before 1 s: nothing */
		run(ENG_MS(700));
		CHECK(E.playing && !E.stop_at);
		key(ENG_VDN, false);
		run(5);
		key(ENG_VUP, true);
		key(ENG_VDN, true);
		run(ENG_MS(990));
		CHECK(E.playing);
		run(ENG_MS(20));
		CHECK(!E.playing && !P.playing && E.mvol == mv); /* 1 s: stop (the kit restarts at 2 s) */
		run(ENG_MS(1500));
		key(ENG_VUP, false);
		key(ENG_VDN, false);
		run(5);
		CHECK(!E.playing && E.mvol == mv);
	}
	printf("  stop: the vol pair held 1 s where it decodes (Function + Play held does nothing "
	       "there); Function + Play held 1 s with the pair off or a key routing\n");
}

/* Function + Play tapped under Function, Function kept down. */
static void sb_enter(void)
{
	key(ENG_FN, true);
	step();
	key(ENG_PLAY, true);
	run(5);
	key(ENG_PLAY, false);
	run(ENG_MS(400) + 2);
}

/* The snap-back hold: Function + Play tapped, Function still down 250 ms after Play came up.
 * The controls are the home layer's; at the Function release everything they changed returns
 * on the snap grid (snap off: at the release), volumes over 20 ms, the faders wait for a move.
 * The tap with Function let go inside 250 ms is the jam arm, at that release.
 */
static void test_snapback(void)
{
	static uint8_t st[512];
	const float v8 = 800.0f / 1023.0f;

	for (int off = 0; off < 2; off++) {
		setup(0, 65536);
		E.cfg.snap_on = off ? ENG_SNAP_OFF : ENG_SNAP_FULL;
		E.jam.blk = st;
		E.jam.room = true;
		play_from_start();
		run(700);
		faders(800, 800, 800, 800);
		run(100);
		/* the jam tap: Function up inside 400 ms arms, at the Function release */
		key(ENG_FN, true);
		step();
		key(ENG_PLAY, true);
		run(5);
		key(ENG_PLAY, false);
		run(40);
		CHECK(E.jam.mode == ENG_JAM_IDLE && !E.snb.st);
		key(ENG_FN, false);
		step();
		CHECK(E.jam.mode == ENG_JAM_ARMED && !E.snb.st);
		/* ... or at another key before the mark (here: a second tap, which disarms) */
		key(ENG_FN, true);
		step();
		key(ENG_PLAY, true);
		run(5);
		key(ENG_PLAY, false);
		run(5);
		key(ENG_PLAY, true);
		step();
		CHECK(E.jam.mode == ENG_JAM_IDLE);
		run(ENG_MS(600)); /* held past a tap: no second toggle, no hold */
		key(ENG_PLAY, false);
		key(ENG_FN, false);
		run(60);
		CHECK(E.jam.mode == ENG_JAM_IDLE && !E.snb.st && E.playing);
		/* a hand's tap: Play down 400 ms, Function up 350 ms after it. Through 0.23.0 both
		 * windows were 250 ms, and this was no tap, then the snap-back hold
		 */
		key(ENG_FN, true);
		step();
		key(ENG_PLAY, true);
		run(ENG_MS(400));
		key(ENG_PLAY, false);
		run(ENG_MS(350));
		CHECK(E.jam.mode == ENG_JAM_IDLE && !E.snb.st && E.snb.at);
		key(ENG_FN, false);
		step();
		CHECK(E.jam.mode == ENG_JAM_ARMED && !E.snb.st && E.playing);
		key(ENG_FN, true); /* and off again */
		step();
		key(ENG_PLAY, true);
		run(5);
		key(ENG_PLAY, false);
		step();
		key(ENG_FN, false);
		run(60);
		CHECK(E.jam.mode == ENG_JAM_IDLE && !E.snb.st && E.playing);
		/* before the hold: slot 3 cut, slot 2's macro up */
		tap(ENG_T3);
		run(60);
		key(ENG_FN, true);
		step();
		fader(1, 500);
		run(100);
		float mac = E.slot[1].mac.v;
		uint8_t dep, mv = E.mvol;

		CHECK(mac > 0.4f && E.slot[2].cut);
		key(ENG_PLAY, true);
		run(5);
		key(ENG_PLAY, false);
		run(ENG_MS(400) - 2);
		CHECK(!E.snb.st && E.keys == 1u << ENG_FN);
		run(4); /* the mark: the hold, no jam arm */
		CHECK(E.snb.st == 1 && !E.keys && E.jam.mode == ENG_JAM_IDLE && E.slot[0].wait);
		CHECK(E.slot[1].mac.v == mac);
		dep = E.pad.dep[1];
		/* the home layer: a volume, cuts, half speed, reverse, a loop */
		fader(0, 300);
		run(150);
		CHECK(fabsf(E.slot[0].vol.v - 300.0f / 1023.0f) < 0.01f && E.slot[1].mac.v == mac);
		tap(ENG_T2); /* slot 2 cut */
		run(60);
		tap(ENG_T3); /* slot 3 back in */
		run(60);
		key(ENG_T4, true);
		step();
		key(ENG_RWD, true);
		run(30);
		key(ENG_RWD, false);
		step();
		key(ENG_T4, false);
		run(60);
		key(ENG_T1, true);
		step();
		key(ENG_FWD, true);
		run(30);
		key(ENG_FWD, false);
		step();
		key(ENG_T1, false);
		run(60);
		tap(ENG_FWD); /* the rocker alone: left out (no nudge, no mix-in) */
		CHECK(!E.mixdir);
		tap(ENG_PLAY); /* a loop, latched */
		run(300);
		CHECK(E.snb.st == 1 && E.loop_on && E.loop_latch && E.slot[1].cut && !E.slot[2].cut);
		CHECK(E.slot[3].half && E.slot[0].rev && !E.slot[0].cut && !E.slot[3].cut);
		/* Function up between two 1/16 points: back on the next one (snap off: now) */
		run_to((E.M / 6000 + 1) * 6000 + 2000);
		int64_t pt = (E.M / 6000 + 1) * 6000;

		key(ENG_FN, false);
		step();
		if (!off) {
			CHECK(E.snb.st == 2 && E.loop_on && E.slot[1].cut && E.slot[3].half);
			run_to(pt - ENG_BLOCK);
			CHECK(E.snb.st == 2 && E.loop_on && E.slot[1].cut && E.slot[3].half);
			run_to(pt + ENG_BLOCK);
		}
		CHECK(!E.snb.st && !E.loop_on && !E.slot[1].cut && E.slot[2].cut && !E.npend);
		CHECK(!E.slot[3].half && !E.slot[0].rev && E.slot[0].wait);
		for (int n = 0; n < 4; n += 3) { /* out of its reversed loop, back from half speed: where the song is */
			const struct eng_voice *v = &E.voice[E.slot[n].va];

			CHECK(v->dir == 1 && !vrl(v) && !v->rj && v->ipos == E.tl[v->tl].S); /* (read ahead through the hold: at once) */
		}
		CHECK(E.slot[0].vol.v < 0.5f); /* the volume glides back (20 ms), no step */
		run(12);
		CHECK(fabsf(E.slot[0].vol.v - v8) < 1e-4f && E.slot[2].mute.v == 0.0f);
		/* not part of it: the macro, the punch depth, the master volume */
		CHECK(E.slot[1].mac.v == mac && E.pad.dep[1] == dep && E.mvol == mv);
		/* the faders wait for a move: fader 1 is at 300, its volume at 800 */
		run(50);
		fader(0, 305);
		run(100);
		CHECK(E.slot[0].wait && fabsf(E.slot[0].vol.v - v8) < 1e-4f);
		fader(0, 340);
		run(100);
		CHECK(!E.slot[0].wait && E.slot[0].vol.v < 0.4f);
		CHECK(E.playing && E.underruns == 0 && P.bad == 0 && E.jam.mode == ENG_JAM_IDLE);
	}
	/* a loop latched before the hold returns: released inside it, the songs play on; at the
	 * end they are back in the same window, in phase */
	setup(0, 65536);
	play_from_start();
	run(700);
	tap(ENG_PLAY);
	run(300);
	int64_t la = E.tl[0].la, lz = E.tl[0].lz;
	int8_t le = E.loop_e;

	CHECK(E.loop_on && E.loop_latch && lz > la);
	sb_enter();
	CHECK(E.snb.st == 1 && E.loop_on && E.tl[0].la == la);
	run(100);
	tap(ENG_PLAY); /* a tap releases it */
	run(700);
	CHECK(!E.loop_on && E.tl[0].S >= lz);
	int64_t ph = (E.tl[0].S - la) % (lz - la);

	key(ENG_FN, false);
	step(); /* (inside the late window or not: by the next 1/16) */
	int64_t adv = 0;

	while (E.snb.st && adv < 70 * ENG_BLOCK) {
		step();
		adv += ENG_BLOCK;
	}
	CHECK(!E.snb.st && E.loop_on && E.loop_latch && E.loop_e == le);
	CHECK(E.tl[0].la == la && E.tl[0].lz == lz && E.tl[0].S >= la && E.tl[0].S < lz);
	CHECK((E.tl[0].S - la) % (lz - la) == (ph + adv + ENG_BLOCK) % (lz - la));
	run(300);
	CHECK(E.loop_on && E.tl[0].S >= la && E.tl[0].S < lz && E.underruns == 0 && P.bad == 0);
	/* again: released, then another loop latched further on: the first is back */
	sb_enter();
	tap(ENG_PLAY);
	run(700);
	tap(ENG_PLAY);
	run(200);
	CHECK(E.snb.st == 1 && E.loop_on && E.loop_latch && E.tl[0].la >= lz && E.loop_e == le);
	key(ENG_FN, false);
	run(70);
	CHECK(!E.snb.st && E.loop_on && E.loop_latch && E.loop_e == le);
	CHECK(E.tl[0].la == la && E.tl[0].lz == lz && E.tl[0].S >= la && E.tl[0].S < lz);
	run(300);
	CHECK(E.loop_on && E.tl[0].S >= la && E.tl[0].S < lz && E.underruns == 0 && P.bad == 0);
	tap(ENG_PLAY); /* its own release, as before the hold */
	run(100);
	CHECK(!E.loop_on);

	/* it lets go by itself: 25 s after its last key press (the Play tap, then any key but
	 * Function: a fader is none), or 100 s after Function went down with a key every 10 s; the
	 * Play row blinking over its last 2 s; Function still down does nothing more */
	for (int fast = 0; fast < 2; fast++) {
		setup(0, fast ? 131072 : 65536);
		play_from_start();
		run(700);
		uint32_t b0 = E.blk, b1;

		sb_enter();
		CHECK(E.snb.st == 1 && E.snb.end == b0 + 1 + ENG_MS(25000)); /* from the Play press */
		if (fast) {
			tap(ENG_PLAY); /* a loop: the 15 s song does not end under the hold */
		}
		b1 = E.blk;
		tap(ENG_T2);
		CHECK(E.snb.end == b1 + ENG_MS(25000));
		faders(1023, 1023, 900, 1023);
		run(1000);
		CHECK(E.snb.end == b1 + ENG_MS(25000)); /* a fader move is no key press */
		while (fast && E.blk + ENG_MS(10000) < b0 + ENG_MS(100000)) {
			run(ENG_MS(10000) - 4); /* a key every 10 s: only the cap ends it */
			tap(ENG_T3);
			tap(ENG_T3);
			CHECK(E.snb.st == 1);
		}
		if (fast) {
			CHECK(E.snb.end == b0 + ENG_MS(100000));
		}
		int lit = 0, dim = 0;

		for (int i = 4; i < 8; i++) { /* held: Function's Play row (dim, the beat lit) */
			lit += E.led[i] == 1023;
			dim += E.led[i] > 0 && E.led[i] < 1023;
		}
		CHECK(E.snb.st == 1 && E.slot[1].cut && (fast ? E.loop_on : lit == 1 && dim == 3));
		while (E.blk < E.snb.end - 300) {
			step();
		}
		for (int i = 0; i < 250; i++) { /* the last 2 s: all four blink together */
			step();
			CHECK(E.led[4] == ((E.blk - 1) % ENG_MS(250) < ENG_MS(125) ? 1023 : 0));
			CHECK(E.led[5] == E.led[4] && E.led[6] == E.led[4] && E.led[7] == E.led[4]);
		}
		CHECK(E.snb.st == 1 && E.slot[1].cut);
		while (E.blk < E.snb.end) {
			step();
		}
		run(70);
		CHECK(!E.snb.st && !E.slot[1].cut && E.playing && !E.keys && !E.loop_on);
		run(500);
		key(ENG_FN, false); /* the hand lets go at last: nothing */
		run(50);
		CHECK(!E.snb.st && !E.slot[1].cut && E.playing && E.jam.mode == ENG_JAM_IDLE && !E.nacks);
	}
	/* a stop inside the hold ends it at once (here: Function + Play is not reachable, the
	 * vol pair is) */
	setup(0, 65536);
	play_from_start();
	run(700);
	sb_enter();
	tap(ENG_T2);
	key(ENG_VDN, true);
	key(ENG_VUP, true);
	run(ENG_MS(1000) + 5);
	CHECK(!E.playing && !E.snb.st && !E.slot[1].cut);
	key(ENG_VDN, false);
	key(ENG_VUP, false);
	key(ENG_FN, false);
	run(5);
	/* stopped: the tap is the jam tap at once, no hold */
	key(ENG_FN, true);
	step();
	key(ENG_PLAY, true);
	run(5);
	key(ENG_PLAY, false);
	step();
	CHECK(E.nacks == 1 && !E.snb.at); /* (no pool here: the arm's nack, at the Play release) */
	run(ENG_MS(400));
	CHECK(!E.snb.st && E.keys == 1u << ENG_FN);
	key(ENG_FN, false);
	run(5);
	printf("  snap-back hold: Function + Play tap, Function down 400 ms more; volumes, cuts, "
	       "reverse, half speed and loops return on the grid (snap off: at the release), a "
	       "latched loop comes back in phase, it lets go by itself 25 s after its last key press "
	       "or 100 s after Function went down\n");
}

/* ---- jams ---- */

static uint8_t jlog[1 << 20];      /* the log as the app writes it (payload bytes) */
static uint32_t jlen;
static uint8_t jst[512];           /* the start state, written at the record start */
static struct eng_item jitems[NSONG + 1];
static uint32_t jam_t0;            /* the recorded jam's first block (the unrecorded run's too) */
static bool jam_sb;                /* jam_gestures: with a snap-back hold over blocks 3782-4200 */
static bool jam_gl;                /* jam_gestures: with a gesture loop (taken 1000-3000, gone at 4350) */
static bool jam_rev;               /* jam_gestures: slot 3 reversed at 310-380, forward again at 4250-4290 */
static uint32_t jam_revn, jam_revw; /* blocks slot 3 was reversed in the run; its loop's jumps */
static uint32_t jam_gln;           /* blocks a gesture loop played in the run */
static bool jam_len;               /* jam_record: the loop's length doubled and halved by the rocker (blocks 200-305) */
static bool jam_bk;                /* jam_record: a granular set; the wash raised to a bake alone at 2000-2400 */
static uint32_t jam_bkn;           /* blocks a bake played alone in the run */
static void bake_songs(int nb);
static void spd_bake_song(uint8_t bits, int nb);
static bool jam_lp_on;             /* jam_replay: with cfg.jam_loop, as the device replays */
static int jam_spd;                /* jam_record: song 0 baked at x 0.75; the song speed a step down at 1200, back at 3300 (2: down before the take) */
static uint32_t jam_spdn;          /* blocks the song played its speed's tracks in the run */

static void jam_spd_tap(int k)
{
	key(ENG_FN, true);
	step();
	key(k, true);
	run(6);
	key(k, false);
	run(6);
	key(ENG_FN, false);
	step();
}

/* step() with the app's side: the ring drained every block, a stop committed at once. */
static void jstep(void)
{
	step();
	if (E.jam.mode == ENG_JAM_REC || E.jam.mode == ENG_JAM_RECEND) {
		jlen += eng_jam_get(&E, jlog + jlen, (uint32_t)(sizeof(jlog) - jlen));
	}
	if (E.jam.mode == ENG_JAM_RECEND) {
		E.jam.done = true;
	}
}

static void fn_play_tap(void)
{
	key(ENG_FN, true);
	jstep();
	key(ENG_PLAY, true);
	jstep();
	key(ENG_PLAY, false);
	jstep();
	key(ENG_FN, false);
	jstep();
}

/* The gestures of the recorded jam, at its block b (posted, applied at the next block). */
static void jam_gestures(uint32_t b)
{
	if (b % 400 == 30 || b % 400 == 40) {
		key(ENG_T1, b % 400 == 30); /* cut tap */
	}
	if (b % 700 == 100 || b % 700 == 105 || b % 700 == 400 || b % 700 == 405) {
		key(ENG_PLAY, b % 700 == 100 || b % 700 == 400); /* loop latch, then release */
	}
	if (jam_rev && (b == 310 || b == 380 || b == 4250 || b == 4290)) {
		key(ENG_T3, b == 310 || b == 4250); /* Track 3 held + fwd: reversed, later forward again */
	}
	if (jam_rev && (b == 315 || b == 320 || b == 4255 || b == 4260)) {
		key(ENG_FWD, b == 315 || b == 4255);
	}
	if (jam_len && b < 700 && (b == 200 || b == 205 || b == 300 || b == 305)) {
		/* the loop's length x 2, then / 2: taken at the release, on its snap point (a release's snap
		 * is not in the log: the replay's check leaves it out)
		 */
		key(b < 250 ? ENG_FWD : ENG_RWD, b == 200 || b == 300);
	}
	if (jam_spd == 1 && (b / 100 == 12 || b / 100 == 33)) { /* Function + rocker: a step down, later back up */
		int k = b < 3000 ? ENG_RWD : ENG_FWD, at = (int)(b % 100);

		if (at == 0 || at == 13) {
			key(ENG_FN, at == 0);
		} else if (at == 1 || at == 7) {
			key(k, at == 1);
		}
	}
	if (jam_bk && b >= 1990 && b <= 2710) { /* Function held: fader 2 to the top (past its pickup), back down */
		if (b == 2000 || b == 2700) {
			key(ENG_FN, b == 2000);
		}
		if (b == 2002 || b == 2004 || b == 2400) {
			fader(1, b == 2004 ? 1020 : 0);
		}
		return;
	}
	if (b % 53 == 0 && (b < 1490 || b > 1620) && !(jam_sb && b >= 3650 && b <= 3790)) {
		fader((int)(b / 53) % 4, (int)(b * 37) % 1024);
	}
	if (b == 1500 || b == 1610) {
		key(ENG_FN, b == 1500); /* the flavor macro of slot 2 */
	}
	if (b > 1505 && b < 1600 && b % 4 == 0) {
		fader(1, (int)(b - 1505) * 10);
	}
	if (b == 2000 || b == 2008) {
		key(ENG_FN, b == 2000); /* cue the next song */
	}
	if (b == 2002 || b == 2005) {
		key(ENG_VUP, b == 2002);
	}
	if (b == 2600 || b == 2606) {
		key(ENG_FWD, b == 2600); /* take all */
	}
	if (b == 2602 || b == 2604) {
		key(ENG_PLAY, b == 2602);
	}
	if (b == 3300 || b == 3310) {
		key(ENG_FN, b == 3300); /* a chord strike: the song has no sound (a nack) */
	}
	if (b == 3302 || b == 3306) {
		key(ENG_T3, b == 3302);
	}
	if (jam_sb && (b == 3650 || b == 4200)) {
		key(ENG_FN, b == 3650); /* a snap-back hold: the Play latch at 3900 and the Track 1
					 * tap at 4030 fall inside it, and are undone at its end */
	}
	if (jam_sb && (b == 3652 || b == 3656)) {
		key(ENG_PLAY, b == 3652);
	}
	if (jam_sb && (b == 4000 || b == 4100 || b == 4290)) {
		/* (the loop latched at 3600 is released at 3900, inside the hold: it comes back) */
		CHECK(E.snb.st == (b != 4290) && E.loop_on == (b == 4290) && E.slot[0].cut == (b == 4100));
	}
	if (jam_gl && (b == 600 || b == 606 || b == 2300 || b == 2306 || b == 4350 || b == 4356)) {
		/* fwd + Function: a take from the next bar line, closed on the one after 2300 (2 bars: the
		 * cut taps, the fader reads and the macro ride in it loop); rwd + Function: the loop goes */
		key(b >= 4300 ? ENG_RWD : ENG_FWD, b % 50 == 0);
	}
	if (jam_gl && (b == 602 || b == 604 || b == 2302 || b == 2304 || b == 4352 || b == 4354)) {
		key(ENG_FN, b % 50 == 2);
	}
	if (jam_gl && (b == 2400 || b == 3100 || b == 4200 || b == 4400)) {
		CHECK(E.gl.st == (b == 2400 ? ENG_GL_END : b == 4400 ? ENG_GL_OFF : ENG_GL_PLAY));
		CHECK(b != 3100 || (E.gl.bars == 2 && E.gl.n > 20));
	}
	jam_gln += E.gl.st == ENG_GL_PLAY;
	if (b == 4500 || b == 4512) {
		key(ENG_FN, b == 4500); /* Function + Play tap: stop */
	}
	if (b == 4502 || b == 4510) {
		key(ENG_PLAY, b == 4502);
	}
}

static uint32_t hash_block(uint32_t h)
{
	for (int i = 0; i < ENG_BLOCK * 2; i++) {
		h = (h ^ (uint16_t)out[i]) * 16777619u;
	}
	return h;
}

/* Record the jam (room = a pool; arm while playing, the next bar starts it). Returns the
 * hash of what was heard from the start to the end.
 */
static const uint8_t *jam_mv; /* the wash's movers in the jam's set (NULL: none) */
static void movers(const uint8_t *m);

static uint32_t jam_record(bool arm)
{
	uint32_t h = 2166136261u;

	setup(0, 65536);
	if (jam_mv) {
		movers(jam_mv);
	}
	E.jam.blk = jst;
	E.jam.room = arm;
	jlen = 0;
	if (jam_bk) {
		E.cfg.pads = ENG_PAD_GRAIN;
	}
	play_from_start();
	run(700);
	if (jam_spd == 2) {
		jam_spd_tap(ENG_RWD);
		run(400);
	}
	fn_play_tap();
	CHECK(E.jam.mode == (arm ? ENG_JAM_ARMED : ENG_JAM_IDLE));
	for (int i = 0; i < 2000 && (E.jam.mode == ENG_JAM_ARMED || (!arm && E.blk <= jam_t0)); i++) {
		jstep();
	}
	CHECK(!arm || (E.jam.mode == ENG_JAM_REC && E.jam.at == 1));
	for (uint32_t b = 1; b < 4600; b++) { /* the jam's block b (its first one has passed) */
		CHECK(!arm || E.jam.mode != ENG_JAM_REC || E.jam.at == b);
		jam_gestures(b);
		jstep();
		jam_bkn += E.bk.cur > 0 && !E.bk.st;
		jam_spdn += E.tl[0].bstep != 0;
		h = hash_block(h);
		if (E.slot[2].va >= 0) { /* a reversed slot: the blocks it is, its loop's jumps */
			static int64_t was;
			const struct eng_voice *v = &E.voice[E.slot[2].va];

			jam_revn += E.slot[2].rev;
			jam_revw += E.slot[2].rev && vrl(v) && v->ipos > was && b > 400;
			was = v->ipos;
		}
	}
	return h;
}

static void jam_items(void)
{
	memcpy(jitems, items, sizeof(items));
	jitems[NSONG] = (struct eng_item){.lba = JAMB, .blocks = 2 + jlen / 504 + 1, .kind = ENG_IT_JAM};
	memcpy(img + 512 * (size_t)(JAMB + 1 - LBA0), jst, 512);
}

/* Replay it: `pre` blocks of other music first (another history), then take the jam item.
 * Returns the hash from the replay's first block to 100 blocks after its end.
 */
static uint32_t jam_replay(int pre)
{
	uint32_t h = 2166136261u, pos = 0;
	int after = -1;
	int64_t bar = INT64_MIN, m0;
	bool landed = !pre;

	setup(0, 65536);
	if (jam_mv) {
		movers(jam_mv);
	}
	E.jam.blk = jst;
	E.jam.room = true;
	E.cfg.jam_loop = jam_lp_on;
	eng_set_list(&E, jitems, NSONG + 1, 0);
	if (pre) {
		play_from_start();
		run(pre);
		cue_next(1);
		take_all(ENG_FWD);
		run(pre);
	}
	CHECK(eng_jam_take(&E, NSONG));
	for (int b = 0; b < 20000 && after < 100; b++) {
		if (E.jam.mode == ENG_JAM_FILL || E.jam.mode == ENG_JAM_PLAY) {
			pos += eng_jam_put(&E, jlog + pos, jlen - pos);
			E.jam.eof = pos == jlen;
		}
		m0 = E.M;
		step();
		jam_gln += E.gl.st == ENG_GL_PLAY;
		jam_bkn += E.jam.mode == ENG_JAM_PLAY && E.bk.cur > 0 && !E.bk.st;
		jam_spdn += E.jam.mode == ENG_JAM_PLAY && E.tl[0].bstep != 0;
		if (E.jam.want == 2) {
			bar = E.jam.bar; /* playing: the take waits, the mix plays on */
			CHECK(E.playing && E.jam.mode == ENG_JAM_IDLE);
		}
		if (!landed && E.jam.mode == ENG_JAM_LOAD) { /* on the bar, not before */
			CHECK(bar != INT64_MIN && m0 >= bar && m0 < bar + ENG_BLOCK);
			landed = true;
		}
		after += after >= 0 || (E.jam.mode != ENG_JAM_PLAY && E.jam.mode != ENG_JAM_FILL &&
					E.jam.mode != ENG_JAM_LOAD && E.jam.ck);
		if (E.jam.mode == ENG_JAM_PLAY || after >= 0) {
			h = hash_block(h);
		}
	}
	CHECK(after >= 100 && landed);
	return h;
}

/* The pass criterion's mechanism on the host: a jam replayed twice (after different
 * histories) is bit-identical, every checkpoint and snap offset of the live run matches.
 */
static void jam_roundtrip(const char *what)
{
	uint32_t live = jam_record(true), lost = E.jam.lost, n = jlen, dry, a, b;

	jam_t0 = E.jam.blk0;
	dry = jam_record(false); /* the same gestures from the same block, not recorded */
	jlen = n;

	CHECK(E.jam.mode == ENG_JAM_IDLE && lost == 0 && jlen > 100);
	CHECK(jlog[jlen - 1] == ENG_JE_END);
	CHECK(dry == live); /* recording is transparent */
	jam_items();
	a = jam_replay(0);
	CHECK(E.jam.ck >= 8 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0 && E.jam.late == 0);
	uint32_t ck = E.jam.ck;

	b = jam_replay(900);
	CHECK(a == b && E.jam.ck == ck && E.jam.ck_bad == 0 && E.jam.snap_bad == 0);
	printf("  %s: %u B log, %u checkpoints matched twice, replay %08x %s\n", what, jlen, ck, a,
	       a == b ? "=" : "!=");
}

/* A key's release that lands on a snap point (the rocker's tap with the Play loop on: the loop's
 * length) is logged without its snap, and the replay's snap check leaves it out.
 */
static void test_jam_release(void)
{
	jam_len = true;
	jam_roundtrip("jam, the loop's length taken at the rocker's release");
	jam_len = false;
}

/* A jam's start state keeps the set's chord settings (byte 387: layout, chord replaces, chord
 * fader 3), so a replay under another set strikes the chords it recorded; an older jam's 0 is
 * steps, off, bend.
 */
static void test_jam_chord_settings(void)
{
	(void)jam_record(true);
	CHECK(E.jam.mode == ENG_JAM_IDLE && jst[387] == 0);
	jst[387] = 1 | 2 | 4; /* as a set with wide, other, filter records it */
	le32(jst + 508, eng_crc32(jst, 508));
	jam_items();
	(void)jam_replay(0);
	CHECK(E.cfg.ch_wide == 1 && E.cfg.ch_cut == 1 && E.cfg.ch_f3 == ENG_F3_FILTER);
	setup(0, 65536); /* and the capture */
	E.cfg.ch_wide = true;
	E.cfg.ch_f3 = ENG_F3_FILTER;
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = 0;
	play_from_start();
	run(700);
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_REC && jst[387] == (1 | 4));
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode != ENG_JAM_IDLE; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE);
	printf("  a jam's start state carries the chord settings\n");
}

/* A jam of a granular set with the wash raised in it (Function, fader 2 to its top: a bake alone,
 * its group not read; back down): the replay plays the bake alone for as long as the live run
 * did, the same twice, with every checkpoint of the live run. (A jam armed while the wash is up
 * waits for it to be down: a start state holds no wash.)
 */
static void test_jam_bk(void)
{
	static const uint8_t mv[6] = {(uint8_t)(ENG_MV_SINE | 31 << 3), ENG_MT_LEVEL, (uint8_t)(ENG_MV_RANDOM | 31 << 3), ENG_MT_PAN | 2 << 3};
	uint32_t a, b, ck, plain = 0;

	lofi_half = true;
	bake_songs(3);
	jam_bk = true;
	for (int pass = 0; pass < 2; pass++) { /* 1: with the wash's movers; the replay moves as the take did */
		jam_mv = pass ? mv : NULL;
		jam_bkn = 0;
		(void)jam_record(true);
		uint32_t live = jam_bkn;

		CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.lost == 0 && jlen > 100 && jlog[jlen - 1] == ENG_JE_END);
		CHECK(live > 100 && live < 500 && E.bk.cur == 0);
		jam_items();
		jam_bkn = 0;
		a = jam_replay(0);
		CHECK(jam_bkn == live);
		ck = E.jam.ck;
		CHECK(E.jam.ck >= 8 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0 && E.jam.late == 0);
		b = jam_replay(900);
		CHECK(a == b && a != plain && E.jam.ck == ck && E.jam.ck_bad == 0 && E.jam.snap_bad == 0);
		CHECK(E.mv[0].on == (pass == 1));
		printf("  jam with the wash raised%s: %u B log, a bake alone for %u blocks, %u checkpoints matched twice, replay %08x %s\n",
		       pass ? " and its movers" : "", jlen, live, ck, a, a == b ? "=" : "!=");
		plain = a;
	}
	jam_mv = NULL;
	jam_bk = false;
	lofi_half = false;
	make_songs();
}

/* A jam on a song baked at a speed: the step down and back in the take (the wash raised while
 * the song plays the step's tracks), and a take begun on the step: the replay is on the same
 * tracks for the same blocks and its checkpoints match the take's.
 */
static void test_jam_spd(void)
{
	lofi_half = true;
	jam_bk = true;
	for (jam_spd = 1; jam_spd <= 2; jam_spd++) {
		spd_bake_song(0x04, 3);
		jam_spdn = jam_bkn = 0;
		(void)jam_record(true);
		uint32_t live = jam_spdn, wash = jam_bkn;

		CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.lost == 0 && jlog[jlen - 1] == ENG_JE_END && E.underruns == 0);
		CHECK(live > 1500 && wash > 100 && E.tl[0].bstep == (jam_spd == 2 ? -1 : 0));
		jam_items();
		jam_spdn = jam_bkn = 0;
		(void)jam_replay(0);
		/* (begun on the step: on its tracks from the take's load, every block the replay plays) */
		CHECK((jam_spd == 2 ? jam_spdn > 4400 && E.tl[0].bstep == -1 : jam_spdn == live) && jam_bkn == wash && E.jam.ck >= 8 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0 && E.jam.late == 0);
		printf("  jam on a baked speed%s: on the speed's tracks for %u blocks, the wash up for %u, %u checkpoints matched\n",
		       jam_spd == 2 ? ", begun on it" : "", live, wash, (unsigned)E.jam.ck);
	}
	jam_spd = 0;
	jam_bk = false;
	lofi_half = false;
	make_songs();
}

static void test_jam_replay(void)
{
	jam_sb = true; /* the hold's keys replay as they played: its state back at the same block */
	jam_roundtrip("jam with a snap-back hold");
	jam_sb = false;
	jam_roundtrip("jam");
	jam_gl = true; /* the loop is made again from the keys and faders that made it */
	jam_gln = 0;
	jam_roundtrip("jam with a gesture loop");
	CHECK(jam_gln > 4 * 1000);
	jam_gl = false;
	jam_rev = true; /* a slot reversed in the take: its loop, from the same place, jumps at the same frames */
	jam_revn = jam_revw = 0;
	jam_roundtrip("jam with a reversed slot");
	CHECK(jam_revn > 2 * 3800 && jam_revw >= 2); /* (the take and the same gestures unrecorded: each 3,900 blocks reversed, a jump or more) */
	jam_rev = false;
}

/* §6.7 log size: a typical and a busy minute (keys + faders as the table), within 2x. */
static uint32_t jam_minute(int keys_per_s, int faders, int pct, int ev_s)
{
	setup(0, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = 0;
	play_from_start();
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		jstep();
	}
	int kp = 500 / keys_per_s, fp = 500 / ev_s;

	for (uint32_t b = 0; b < 30000; b++) {
		if (b % (uint32_t)kp == 0 || b % (uint32_t)kp == 20) {
			key(ENG_T1 + (int)(b / (uint32_t)kp) % 4, b % (uint32_t)kp == 0);
		}
		for (int f = 0; f < faders; f++) { /* moving pct % of each 10 s */
			if (b % 5000 < (uint32_t)(50 * pct) && b % (uint32_t)fp == (uint32_t)f) {
				fader(f, 200 + (int)(b % 5000) / 8 + 3 * f);
			}
		}
		jstep();
	}
	fn_play_tap();
	for (int i = 0; i < 10 && E.jam.mode != ENG_JAM_IDLE; i++) {
		jstep();
	}
	return (jlen + 503) / 504 * 512 / 2; /* event blocks per minute (30,000 blocks = 1 min) */
}

static void test_jam_size(void)
{
	uint32_t typ = jam_minute(3, 1, 30, 40), busy = jam_minute(6, 2, 50, 60);

	/* §6.7: ~3.5 + 0.4 KB / min typical, ~12.4 + 1.2 busy */
	CHECK(typ * 2 >= 3900 && typ <= 2 * 3900);
	CHECK(busy * 2 >= 13600 && busy <= 2 * 13600);
	printf("  jam log: typical %u B/min (3,900), busy %u B/min (13,600)\n", typ, busy);
}

/* A ring nobody drains: events are dropped and counted, the audio never waits. */
static void test_jam_overflow(void)
{
	setup(0, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	play_from_start();
	fn_play_tap();
	run(2000);
	CHECK(E.jam.mode == ENG_JAM_REC);
	for (int b = 0; b < 600; b++) {
		fader(b % 4, (b * 97) % 1024);
		step();
	}
	CHECK(E.jam.lost > 0 && E.jam.mode == ENG_JAM_REC && E.playing);
	E.jam.room = false;
	key(ENG_FN, true); /* stop; nobody commits: the next arm nacks while it saves */
	step();
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	step();
	key(ENG_FN, false);
	step();
	CHECK(E.jam.mode == ENG_JAM_RECEND);
	uint32_t nk = E.nacks;

	fn_play_tap();
	CHECK(E.nacks == nk + 1 && E.jam.mode == ENG_JAM_IDLE); /* jstep committed it meanwhile */
}

/* ---- master record ---- */

#define MR_FRAMES (5000 * ENG_BLOCK)
#define JST_FLAGS 383 /* start state: u8 flags (1 playing, 2 started, 4 master record) */
static uint8_t mr_rec[(MR_FRAMES / ADPCM_FRAMES + 2) * ADPCM_BLOCK]; /* the written ring blocks */
static int16_t mr_pcm[2 * MR_FRAMES];                              /* the jam blocks' output */
static uint32_t mr_n, mr_f;

/* jstep() + the app's audio writer (drain = take the ring's blocks) + the jam blocks' output */
static void mstep(bool drain)
{
	jstep();
	if (E.jam.ar == 2 && E.jam.mode == ENG_JAM_REC && mr_f + ENG_BLOCK <= MR_FRAMES) {
		memcpy(mr_pcm + 2 * mr_f, out, sizeof(out));
		mr_f += ENG_BLOCK;
	}
	for (uint32_t a = eng_mrec_avail(&E); drain && a; a = eng_mrec_avail(&E)) {
		uint32_t n = eng_mrec_run(&E, 0);

		n = n < a ? n : a;
		CHECK((mr_n + n) * ADPCM_BLOCK <= sizeof(mr_rec));
		memcpy(mr_rec + mr_n * ADPCM_BLOCK, eng_mrec_blk(&E, 0), n * ADPCM_BLOCK);
		mr_n += n;
		eng_mrec_done(&E, n);
	}
}

/* The host encoder over pcm (frames), the tail padded with silence: the blocks. */
static uint32_t mr_host(const int16_t *pcm, uint32_t frames, uint8_t *dst)
{
	struct adpcm_enc s = {0};
	uint32_t n = 0;

	for (uint32_t f = 0; f < frames || s.k; f++) {
		n += adpcm_enc_frame(&s, dst + n * ADPCM_BLOCK, f < frames ? pcm[2 * f] : 0,
				     f < frames ? pcm[2 * f + 1] : 0);
	}
	return n;
}

/* Record the jam_gestures jam with the master record on (voices 7-8 reserved, a take-all
 * rolling through it). The ring's blocks = the host encoder over the jam blocks' output;
 * voices 7-8 stay free; the replay admits under the same reserve: every checkpoint matches,
 * and the replay's output through the host encoder = the recording byte for byte.
 */
static void test_mrec(void)
{
	static uint8_t host[sizeof(mr_rec)];

	setup(0, 65536);
	E.cfg.mrec = true;
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = mr_n = mr_f = 0;
	play_from_start();
	run(700);
	int budget = eng_fx_budget(&E);

	fn_play_tap();
	CHECK(E.jam.mode == ENG_JAM_ARMED && E.jam.ar == 1);
	CHECK(eng_fx_budget(&E) == budget - ENG_MREC_CY);
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		mstep(true);
	}
	CHECK(E.jam.mode == ENG_JAM_REC && E.jam.ar == 2);
	CHECK(jst[JST_FLAGS] & 4u);
	bool free78 = true;

	for (uint32_t b = 1; b < 4600; b++) {
		jam_gestures(b);
		mstep(true);
		free78 &= E.jam.mode != ENG_JAM_REC ||
			  (E.voice[ENG_VOICES - 2].tl < 0 && E.voice[ENG_VOICES - 1].tl < 0);
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.ar == 0 && E.jam.adrop == 0 && E.jam.lost == 0);
	CHECK(free78);
	uint32_t frames = E.jam.at * ENG_BLOCK, nh = mr_host(mr_pcm, mr_f, host);

	CHECK(mr_f == frames && mr_n == (frames + ADPCM_FRAMES - 1) / ADPCM_FRAMES);
	CHECK(nh == mr_n && memcmp(host, mr_rec, mr_n * ADPCM_BLOCK) == 0);
	CHECK(eng_fx_budget(&E) > budget - ENG_MREC_CY || E.voice[0].tl >= 0); /* reserve let go */

	/* the replay: same reserve, every checkpoint; its output = the recording */
	uint32_t n = mr_n, pos = 0, f = 0;

	jam_items();
	setup(0, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	eng_set_list(&E, jitems, NSONG + 1, 0);
	CHECK(eng_jam_take(&E, NSONG));
	for (int b = 0; b < 20000 && (E.jam.mode != ENG_JAM_IDLE || !f); b++) {
		if (E.jam.mode == ENG_JAM_FILL || E.jam.mode == ENG_JAM_PLAY) {
			pos += eng_jam_put(&E, jlog + pos, jlen - pos);
			E.jam.eof = pos == jlen;
		}
		step();
		if (E.jam.mode == ENG_JAM_PLAY) {
			CHECK(E.jam.ar == 1 && E.voice[ENG_VOICES - 2].tl < 0 && E.voice[ENG_VOICES - 1].tl < 0);
			if (f + ENG_BLOCK <= MR_FRAMES) {
				memcpy(mr_pcm + 2 * f, out, sizeof(out));
			}
			f += ENG_BLOCK;
		}
	}
	CHECK(E.jam.ck >= 8 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0 && E.jam.late == 0);
	CHECK(f == frames && E.jam.ar == 0);
	CHECK(mr_host(mr_pcm, f, host) == n && memcmp(host, mr_rec, n * ADPCM_BLOCK) == 0);
	printf("  master record: %u blocks (%u frames), = host encoder, replay = recording (%u "
	       "checkpoints)\n", n, frames, E.jam.ck);
}

/* The arm is a latch: refused (nack, not armed) over the read budget; a ring nobody drains
 * drops blocks (counted), audio goes on, the next block carries the gap.
 */
static void test_mrec_refuse_gap(void)
{
	setup(0, 65536);
	E.cfg.mrec = true;
	E.jam.blk = jst;
	E.jam.room = true;
	play_from_start();
	run(300);
	uint32_t nk = E.nacks, cap = E.capacity;

	E.capacity = 700; /* 4 voices (380 blk/s) + 190 over 0.6 x 700 */
	fn_play_tap();
	CHECK(E.nacks == nk + 1 && E.jam.mode == ENG_JAM_IDLE && E.jam.ar == 0);
	E.capacity = cap;

	jlen = mr_n = mr_f = 0;
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		mstep(true);
	}
	CHECK(E.jam.mode == ENG_JAM_REC);
	for (int b = 0; b < 600; b++) { /* ~114 blocks encoded, 32 fit */
		mstep(false);
	}
	uint32_t drop = E.jam.adrop;

	CHECK(drop > 50 && E.playing && E.jam.mode == ENG_JAM_REC);
	for (int b = 0; b < 30; b++) {
		mstep(true);
	}
	CHECK(mr_n > 32);
	uint8_t *g = mr_rec + 32 * ADPCM_BLOCK; /* the block after the full ring */

	CHECK((uint32_t)(g[3] | g[7] << 8) == drop);
	uint32_t marked = 0;

	for (uint32_t i = 0; i < mr_n; i++) {
		marked += mr_rec[i * ADPCM_BLOCK + 3] | mr_rec[i * ADPCM_BLOCK + 7] << 8;
	}
	CHECK(marked == drop && E.jam.adrop == drop);
	fn_play_tap();
	jstep(); /* (the tap acts at the Function release: saved a block later) */
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.ar == 0);
}

/* Header byte 31, bits 5-7: the ratio of the set tempo a pre-stretched song was counted at (the
 * studio's own; the engine does not read them). A song with any of the eight values there parses,
 * and plays to the sample as the same song with 0.
 */
static void test_ratio_bits(void)
{
	uint32_t plain[2] = {0, 0};

	make_songs();
	for (int v = 0; v < 8; v++) {
		for (int i = 0; i < 3; i++) {
			uint8_t *h = img + (size_t)i * SLEN * 512;
			struct eng_song s;

			h[31] = (uint8_t)(0x11 | v << 5); /* grid, pre-stretched */
			le32(h + 508, eng_crc32(h, 508));
			CHECK(eng_song_parse(h, LBA(i), SLEN, &s) == 0 && s.tflags == h[31]);
		}
		uint32_t a = script(2), b = script_mix();

		if (v == 0) {
			plain[0] = a;
			plain[1] = b;
		}
		CHECK(a == plain[0] && b == plain[1]);
	}
	make_songs();
}

static void bench(void)
{
	setup(0, 65536);
	play_from_start();
	cue_next(1);
	key(ENG_FWD, true);
	step();
	faders(0, 0, 0, 0);
	step();
	faders(512, 512, 512, 512);
	run(300);
	key(ENG_FWD, false);
	CHECK(voices_used() == 8);
	clock_t t0 = clock();

	run(10000);
	double us = (double)(clock() - t0) * 1e6 / CLOCKS_PER_SEC / 10000.0;

	printf("  cpu: %.2f us per 2 ms block on this host, 8 voices\n", us);

	/* 4 all-slots follower lanes on 4 slots, scaled by one 1.0x voice against a cut one (the
	 * table: 58 - 10 cycles)
	 */
	double t[3];

	for (int i = 0; i < 3; i++) {
		setup(0, 65536);
		play_from_start();
		if (i == 1) {
			tap(ENG_T4);
		}
		if (i == 2) {
			memset(setrec, 0, sizeof(setrec));
			for (int l = 0; l < 4; l++) {
				set_lane(l, LANE(ENG_LS_FOLLOW, 0, -4, ENG_LB_VOL, 4, 0, 0, 0, 0, 0, 0, 0,
						 (uint8_t)(l * 52 + 10), 0, 100));
			}
			eng_lanes_set(&E, set_seal());
		}
		run(50);
		t0 = clock();
		run(5000);
		t[i] = (double)(clock() - t0);
	}
	printf("  cpu lanes: 4 follower lanes %.3f us per block, a voice %.3f: ~%.0f cycles/frame\n",
	       (t[2] - t[0]) * 1e6 / CLOCKS_PER_SEC / 5000.0, (t[0] - t[1]) * 1e6 / CLOCKS_PER_SEC / 5000.0,
	       t[0] > t[1] ? 48.0 * (t[2] - t[0]) / (t[0] - t[1]) : 0.0);
}

/* The host cycle model of the decode (README "CPU report"): stored frames decoded in each
 * audio block, 4 plain stems at 1.0x, against the old whole-block decode (504 frames the
 * moment a voice enters a block). M4 cycles from the adpcm_dec_run loop's listing: 28
 * instructions a stereo frame, 5 loads + 2 stores (DEC_CY). The 4 stems of a song cross their
 * blocks in the same audio block, so the old decode put 4 x 504 frames into one block.
 */
#define DEC_CY 33
static void cpu_model(int *now_pk, int *old_pk, int *mean)
{
	uint32_t nmax = 0, omax = 0, sum = 0;

	run(300);
	for (int b = 0; b < 3000; b++) {
		uint32_t d0 = eng_prof_dec, b0 = eng_prof_blk;

		step();
		uint32_t d = eng_prof_dec - d0, o = (eng_prof_blk - b0) * (ENG_FPB - 1);

		nmax = d > nmax ? d : nmax;
		omax = o > omax ? o : omax;
		sum += d;
	}
	*now_pk = (int)(nmax * DEC_CY / ENG_BLOCK);
	*old_pk = (int)(omax * DEC_CY / ENG_BLOCK);
	*mean = (int)(sum / 3000u * DEC_CY / ENG_BLOCK);
}

static void test_cpu_model(void)
{
	int now, old, mean;

	setup(0, 65536);
	faders(1023, 1023, 1023, 1023);
	play_from_start();
	cpu_model(&now, &old, &mean);
	CHECK(E.underruns == 0 && now * 3 < old && mean > 120 && mean < 140);
	printf("  cpu model: 4 stems decode %d cycles/frame mean; worst block %d (whole-block decode: "
	       "%d)\n", mean, now, old);
}

/* ---- feedback 1: triple taps ---- */

/* A Play tap session: `taps` taps `gap` blocks apart, then 2,000 blocks; the hash of every
 * block from the first tap. Pinned against 0.13.0 (no triple taps): a single tap, and a tap
 * pair (a loop and its release), sound exactly as they did.
 */
#define PTAP1_HASH 0xef8e5f0au
#define PTAP2_HASH 0xddf97bb8u

static uint32_t script_ptap(int taps, int gap)
{
	uint32_t h = 2166136261u;

	setup(0, 65536);
	play_from_start();
	run(1001);
	for (int t = 0; t < taps; t++) {
		key(ENG_PLAY, true);
		step();
		h = hash_out(h);
		key(ENG_PLAY, false);
		for (int b = 1; b < gap; b++) {
			step();
			h = hash_out(h);
		}
	}
	for (int b = 0; b < 2000; b++) {
		step();
		h = hash_out(h);
	}
	return h;
}

static void run_to_beat(void)
{
	int64_t beat = (E.M / 24000 + 1) * 24000, m0 = E.M;

	while (E.npend && E.M < beat + 24000) {
		m0 = E.M;
		step();
	}
	CHECK(!E.npend && beat >= m0 && beat < E.M);
}

static void test_triple_taps(void)
{
	uint32_t h1 = script_ptap(1, 0), h2 = script_ptap(2, 20);

	CHECK(h1 == PTAP1_HASH && h2 == PTAP2_HASH);
	/* the window: the note value nearest 250 ms (1/2 beat at 120 BPM), clamped to the loop */
	setup(0, 65536);
	play_from_start();
	run(1500); /* (a bar in: slot 2 can be reversed) */
	/* setup: slot 1 half, slot 2 reversed, slot 4 cut, a latched loop */
	key(ENG_T1, true);
	step();
	key(ENG_RWD, true);
	run(3);
	key(ENG_RWD, false);
	run(3);
	key(ENG_T1, false);
	step();
	key(ENG_T2, true);
	step();
	key(ENG_FWD, true);
	run(3);
	key(ENG_FWD, false);
	run(3);
	key(ENG_T2, false);
	step();
	tap(ENG_T4);
	tap(ENG_PLAY);
	run(200);
	CHECK(E.slot[0].half && E.slot[1].rev && E.slot[3].cut && E.loop_on && E.loop_latch);
	/* 3 taps, 130 blocks apart (over the 125 block window): no reset, taps as before */
	for (int t = 0; t < 3; t++) {
		tap(ENG_PLAY);
		run(128);
	}
	run(50);
	CHECK(!E.npend && !E.loop_on && E.slot[0].half && E.slot[1].rev); /* release, loop, release */
	/* a loop of 1/8 beat clamps the window to 31 blocks: 40 apart is no triple tap */
	tap(ENG_PLAY);
	run(50);
	CHECK(E.loop_on);
	E.loop_e = -3;
	for (int t = 0; t < 3; t++) {
		run(38);
		tap(ENG_PLAY);
	}
	run(50);
	CHECK(!E.loop_on && E.slot[0].half); /* release, loop, release */
	/* a triple tap: reset on the beat; cuts kept */
	tap(ENG_PLAY);
	run(50);
	CHECK(E.loop_on);
	uint32_t nk = E.nacks;

	tap(ENG_PLAY);
	run(10);
	tap(ENG_PLAY);
	run(10);
	tap(ENG_PLAY);
	CHECK(E.npend == 1);
	run_to_beat();
	CHECK(!E.loop_on && !E.slot[0].half && !E.slot[1].rev && E.slot[3].cut && E.nacks == nk);
	for (int n = 0; n < 3; n++) {
		CHECK(E.voice[E.slot[n].va].dir == 1 && E.voice[E.slot[n].va].ipos == E.tl[0].S);
	}
	run(500);
	CHECK(E.underruns == 0 && P.bad == 0);
	printf("  triple taps: Play = reset on the beat; single taps unchanged (pinned)\n");
}

/* ---- feedback 1: lo-fi songs, the tape bed ---- */

/* A lo-fi song (24 / 12 kHz stored, each stored frame held 2 / 4 song frames): the stream at
 * 1.0x is the held stored frames, sample for sample; the reads and the decode drop by 2^sh;
 * the tape bed sounds under the "other" stem (and only there) at its gain.
 */
/* The end of the songs: at 48, 24 and 12 kHz, a lo-fi mix at 24 kHz, and granular on drums: the output follows the songs to their last frame, then silence (granular: its tail,
 * gone in 4 s); the transport stops, the songs rewind to frame 0 (not a block on: the stop's fade
 * block no longer plays their first frames), and play again from there, frame exact.
 */
/* A song's end: the list's next one plays by itself, at its own tempo; one cued by hand comes
 * first; the last one stops (test_song_end).
 */
static void test_song_next(void)
{
	for (int hand = 0; hand < 2; hand++) {
		int gap = 0, songs = 1;

		setup_cap(1);
		play_from_start();
		if (hand) {
			cue_next(1);
			cue_next(1);
		}
		for (int b = 0; b < (hand ? 2 : 3) * (FRAMES / ENG_BLOCK + 500); b++) {
			int was = slot_song(0);

			step();
			songs += slot_song(0) != was;
			gap += !E.playing && slot_song(0) != 2;
			CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
		}
		CHECK(songs == (hand ? 2 : 3) && slot_song(0) == 2 && slot_song(3) == 2);
		CHECK(!E.playing && !E.next_up && E.bpm == 100u << 16 && gap < 200);
		CHECK(E.nacks == 0 && E.underruns == 0 && P.bad == 0);
	}
	printf("  song end: the next song plays by itself (a cued one first), the last one stops\n");
}

static void test_song_end(void)
{
	for (int k = 0; k < 5; k++) {
		int sh = k >= 3 ? 1 : k, stop = -1, after = 0, tail = 0, rbad = 0;

		lofi_sh = sh;
		lofi_half = k >= 3;
		make_songs();
		setup(0, 65536);
		eng_set_list(&E, items, 1, 0); /* nothing after it */
		play_from_start();
		if (k == 4) {
			CHECK(eng_fx_latch(&E, ENG_FX_GRAIN, 0)); /* (from outside: it left the chains) */
		}
		for (int b = 1; b < FRAMES / ENG_BLOCK + 2500; b++) {
			step();
			stop = stop < 0 && !E.playing ? b : stop;
			for (int i = 0; i < 2 * ENG_BLOCK; i++) {
				int a = abs(out[i]);

				after = b > FRAMES / ENG_BLOCK + (k >= 3) && a > after ? a : after;
				tail = b > FRAMES / ENG_BLOCK + 2000 && a > tail ? a : tail;
			}
		}
		CHECK(stop == FRAMES / ENG_BLOCK - 1 && E.tl[0].S == 0 && E.tl[0].sfrac == 0);
		CHECK(k == 4 ? tail == 0 : after == 0);
		CHECK(E.underruns == 0 && P.bad == 0);
		if (k < 3) { /* play again: from frame 0, exact */
			faders(1023, 0, 0, 0);
			run(300);
			key(ENG_PLAY, true);
			step();
			key(ENG_PLAY, false);
			for (int b = 1; b < 500; b++) {
				step();
				for (int i = 0; i < ENG_BLOCK; i++) {
					int f = (b * ENG_BLOCK + i) >> sh;

					rbad += out[2 * i] != expect((float)ref[0][0][2 * f]) ||
						out[2 * i + 1] != expect((float)ref[0][0][2 * f + 1]);
				}
			}
			CHECK(rbad == 0);
		}
		printf("  song end, %d kHz%s: stops at its last block, then %s; rewound to 0%s\n",
		       48 >> sh, k == 3 ? ", 24 kHz mix" : k == 4 ? ", 24 kHz mix, granular" : "",
		       k == 4 ? "granular's tail (gone in 4 s)" : "silence",
		       k < 3 ? ", plays again frame exact" : "");
	}
	lofi_sh = 0;
	lofi_half = false;
	make_songs();
}

static void test_lofi(void)
{
	for (int sh = 1; sh <= 2; sh++) {
		int bad = 0, now, old, mean;

		lofi_sh = sh;
		make_song(0, 120, 0);
		setup(3, 65536);
		CHECK(E.tl[0].song.sh == sh);
		faders(1023, 0, 0, 0);
		run(100);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		for (int b = 1; b < 1500; b++) {
			step();
			for (int i = 0; i < ENG_BLOCK; i++) {
				int f = (b * ENG_BLOCK + i) >> sh;

				bad += out[2 * i] != expect((float)ref[0][0][2 * f]) ||
				       out[2 * i + 1] != expect((float)ref[0][0][2 * f + 1]);
			}
		}
		CHECK(bad == 0 && E.underruns == 0 && P.bad == 0);
		CHECK(E.voice[0].sh == sh);
		setup(0, 65536);
		faders(1023, 1023, 1023, 1023);
		play_from_start();
		cpu_model(&now, &old, &mean);
		CHECK(E.underruns == 0 && mean < 140 >> sh);
		printf("  lo-fi %d kHz: held frames exact, decode %d cycles/frame (worst block %d)\n",
		       48 >> sh, mean, now);
	}
	/* the tape bed: on the master of a lo-fi song that has it (header byte 504), constant with
	 * every fader down and every slot cut, the same left and right, costed; under the master
	 * volume; silent when stopped; after the grains, the band bank and the echoes, which do
	 * not take it
	 */
	double e2[2] = {0, 0};

	for (int hiss = 0; hiss < 2; hiss++) {
		int c0, nz = 0;
		bool same = true;

		lofi_sh = 1;
		lofi_hiss = 0;
		make_song(0, 120, 0);
		setup(0, 65536);
		c0 = eng_fx_cycles(&E);
		lofi_hiss = hiss ? 1 : 0;
		make_song(0, 120, 0);
		setup(0, 65536);
		CHECK(eng_fx_cycles(&E) == c0 + (hiss ? (ENG_BED_CY + E.hs) >> E.hs : 0));
		E.cfg.pads = ENG_PAD_GRAIN;
		no_thaw();
		faders(0, 0, 0, 0);
		for (int b = 0; b < 20; b++) { /* stopped: nothing */
			step();
			for (int i = 0; i < ENG_BLOCK * 2; i++) {
				nz += out[i] != 0;
			}
		}
		CHECK(nz == 0);
		play_from_start();
		no_thaw();
		faders(0, 0, 0, 0);
		run(99);
		for (int n = 0; n < ENG_SLOTS; n++) {
			tap(ENG_T1 + n);
		}
		run(50);
		CHECK(E.slot[0].cut && E.slot[3].cut);
		for (int b = 0; b < 500; b++) {
			step();
			for (int i = 0; i < ENG_BLOCK; i++) {
				e2[hiss] += (double)out[2 * i] * (double)out[2 * i];
				same &= out[2 * i] == out[2 * i + 1];
			}
		}
		CHECK(same);
		nz = 0;
		for (int i = 0; i < FX_GRAIN_LEN; i++) {
			nz += ((const uint8_t *)E.grain.buf)[i] != ((const uint8_t *)E.grain.buf)[0];
		}
		CHECK(nz == 0); /* the window (the stems silent) holds no bed */
		if (hiss) {
			/* the grains at the wash end of fader 2 (feedback, the echo-verb): the floor is
			 * still the bare bed; then the level from the tuning record: half is 6 dB less,
			 * 0 is off
			 */
			double w2 = 0.0, h2 = 0.0;

			key(ENG_FN, true);
			run(5);
			no_thaw();
			fader(1, 100);
			run(2);
			fader(1, 1023);
			run(1000);
			CHECK(E.gr.in && E.gr.von && E.gr.p[ENG_GP_FEEDBACK] >= 128 && E.gr.p[ENG_GP_KEEP] > 200);
			for (int b = 0; b < 500; b++) {
				step();
				for (int i = 0; i < ENG_BLOCK; i++) {
					w2 += (double)out[2 * i] * (double)out[2 * i];
				}
			}
			CHECK(w2 > 0.8 * e2[1] && w2 < 1.25 * e2[1]); /* within 1 dB (in the window: + 16 to 21) */
			fader(1, 0);
			run(30);
			key(ENG_FN, false);
			run(500);
			CHECK(E.cfg.bed == ENG_BED_LVL);
			E.cfg.bed = ENG_BED_LVL / 2;
			for (int b = 0; b < 500; b++) {
				step();
				for (int i = 0; i < ENG_BLOCK; i++) {
					h2 += (double)out[2 * i] * (double)out[2 * i];
				}
			}
			CHECK(h2 > 0.2 * e2[1] && h2 < 0.32 * e2[1]);
			E.cfg.bed = 0;
			run(2);
			nz = 0;
			for (int i = 0; i < ENG_BLOCK * 2; i++) {
				nz += out[i] != 0;
			}
			CHECK(nz == 0);
			printf("  tape bed: the grains' wash over it %+.1f dB, bed_lvl halved %+.1f dB, 0 = off\n",
			       10.0 * log10(w2 / e2[1]), 10.0 * log10(h2 / e2[1]));
		}
	}
	double rms = sqrt(e2[1] / (500.0 * ENG_BLOCK)) / 32768.0;

	CHECK(e2[0] == 0.0 && rms > 0.000375 && rms < 0.0015); /* nothing without; about -63 dBFS out */
	printf("  tape bed: %.1f dBFS rms on the master (x 0.5625 master volume)\n", 20.0 * log10(rms));
	lofi_sh = 0;
	lofi_hiss = 0;
	make_song(0, 120, 0);
}

/* Lo-fi per stem (header version 2, byte 198): each stem's stored frames held 2^sh of its own,
 * exact, in a 48 kHz mix while any stem is at 48 kHz; the mix runs at 24 kHz once every stem is
 * lo-fi (24 or 12). A version 1 header gives every stem its rate; a stem rate of 3 is refused.
 */
static void test_lofi_stems(void)
{
	static const int8_t mix[4] = {0, 1, 2, 1}, low[4] = {1, 2, 2, 1};
	struct eng_song s;

	memcpy(stem_sh, mix, 4);
	make_song(0, 120, 0);
	CHECK(eng_song_parse(img, 0, SLEN, &s) == 0 && s.sh == 0);
	CHECK(s.stem[0].sh == 0 && s.stem[1].sh == 1 && s.stem[2].sh == 2 && s.stem[3].sh == 1);
	for (int n = 0; n < 4; n++) {
		int bad = 0, sh = mix[n];

		lofi_half = true;
		setup(3, 65536);
		faders(n == 0 ? 1023 : 0, n == 1 ? 1023 : 0, n == 2 ? 1023 : 0, n == 3 ? 1023 : 0);
		run(100);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		CHECK(eng_hs(&E) == 0); /* a 48 kHz stem: the mix stays at 48 */
		for (int b = 1; b < 800; b++) {
			step();
			for (int i = 0; i < ENG_BLOCK; i++) {
				int f = (b * ENG_BLOCK + i) >> sh;

				bad += out[2 * i] != expect((float)ref[0][n][2 * f]) ||
				       out[2 * i + 1] != expect((float)ref[0][n][2 * f + 1]);
			}
		}
		CHECK(bad == 0 && E.underruns == 0 && P.bad == 0);
		CHECK(E.voice[n].sh == sh);
	}
	memcpy(stem_sh, low, 4);
	make_song(0, 120, 0);
	setup(0, 65536);
	play_from_start();
	CHECK(eng_hs(&E) == 1 && E.voice[0].sh == 1 && E.voice[1].sh == 2 && E.underruns == 0);
	lofi_half = false;
	img[198] |= 3u << 2; /* a stem at "3": not a rate */
	le32(img + 508, eng_crc32(img, 508));
	CHECK(eng_song_parse(img, 0, SLEN, &s) != 0);
	memset(stem_sh, -1, 4);
	lofi_sh = 2;
	make_song(0, 120, 0); /* version 1: every stem at the song's rate */
	CHECK(eng_song_parse(img, 0, SLEN, &s) == 0 && s.stem[0].sh == 2 && s.stem[3].sh == 2);
	lofi_sh = 0;
	lofi_half = false;
	make_song(0, 120, 0);
	printf("  lo-fi per stem: 48/24/12/24 exact each in a 48 kHz mix; all lo-fi -> 24 kHz mix\n");
}

/* A lo-fi mix at 24 kHz (eng_hs): every stored frame is one sample (24 kHz) or two (12 kHz),
 * the upsampler's even output frames are its input UP_K samples back, exactly; the admission
 * halves each rendered item (a voice but for its decode share) and adds the upsampler; resampling (off tempo)
 * runs; the brake and the chord are covered at this rate by their own tests (setup_cap
 * runs the default, 24 kHz). Host time per block against the same mix at 48 kHz.
 */
/* A mono stem (header byte 197 bit n): its left channel decoded into both sides, sample for
 * sample; its voice costs half a decode less (VDEC at 48 kHz); bits of other stems untouched.
 */
static void test_mono(void)
{
	int bad = 0;

	make_song(0, 120, 0);
	img[197] = 1;
	le32(img + 508, eng_crc32(img, 508));
	setup(3, 65536);
	CHECK(E.tl[0].song.mono == 1);
	faders(1023, 1023, 1023, 1023);
	run(100);
	int c1 = eng_fx_budget(&E);

	faders(1023, 0, 0, 0);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	for (int b = 1; b < 800; b++) {
		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			int f = b * ENG_BLOCK + i, l = expect((float)ref[0][0][2 * f]);

			bad += out[2 * i] != l || out[2 * i + 1] != l;
		}
	}
	CHECK(bad == 0 && E.underruns == 0 && P.bad == 0 && E.voice[E.slot[0].va].mono &&
	      !E.voice[E.slot[1].va].mono);
	img[197] = 0;
	make_song(0, 120, 0);
	setup(3, 65536);
	faders(1023, 1023, 1023, 1023);
	run(100);
	CHECK(c1 - eng_fx_budget(&E) == E.cfg.cost[ENG_CY_VDEC]);
	printf("  mono stem: left into both, exact; its voice %d cycles less\n", E.cfg.cost[ENG_CY_VDEC]);
}

/* Song 0 with stem pans (header 505, 6 bits a stem) and mono bits (197), a macro on stem 0. */
static void pan_song(const int8_t p[4], uint8_t mono, const uint8_t *mac)
{
	uint32_t u = 0;

	make_song(0, 120, 0);
	for (int n = 0; n < 4; n++) {
		u |= (uint32_t)(p[n] & 63) << 6 * n;
	}
	img[505] = (uint8_t)u;
	img[506] = (uint8_t)(u >> 8);
	img[507] = (uint8_t)(u >> 16);
	img[197] = mono;
	if (mac) {
		memcpy(img + 392, mac, 25);
	}
	le32(img + 508, eng_crc32(img, 508));
}

/* Stem 0 alone from the start: its energy per side over blocks 300-800 (after the pan ramp). */
static void pan_play(double en[2], int *cy)
{
	setup(3, 65536);
	faders(1023, 0, 0, 0);
	run(100);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	en[0] = en[1] = 0.0;
	for (int b = 1; b < 800; b++) {
		step();
		for (int i = 0; b >= 300 && i < ENG_BLOCK; i++) {
			en[0] += (double)out[2 * i] * out[2 * i];
			en[1] += (double)out[2 * i + 1] * out[2 * i + 1];
		}
	}
	*cy = eng_fx_cycles(&E);
}

/* Pan (header 505; a macro's slot param 3; a lane bound to pan): a stereo stem as a balance (the
 * near side untouched, the far side off at the end), a mono one as a point (constant power:
 * +3 dB at the end, L^2 + R^2 the same anywhere); a panned slot costs ENG_PAN_CY. Center = the
 * exact output of before.
 */
static void test_pan(void)
{
	static const int8_t C0[4] = {0}, LEFT[4] = {-31}, RIGHT[4] = {31}, MID[4] = {-16};
	double c[2], m[2], x[2];
	int cy0, cy1, cyx;

	pan_song(C0, 0, NULL);
	pan_play(c, &cy0);
	pan_song(LEFT, 0, NULL);
	pan_play(x, &cy1);
	CHECK(x[1] == 0.0 && x[0] == c[0] && E.slot[0].pan == -1.0f); /* balance: right off, left as is */
	CHECK(cy1 - cy0 == ENG_PAN_CY);
	pan_song(C0, 1, NULL);
	pan_play(m, &cyx);
	pan_song(RIGHT, 1, NULL);
	pan_play(x, &cyx);
	CHECK(x[0] == 0.0 && x[1] / m[1] > 1.99 && x[1] / m[1] < 2.01); /* a point: +3 dB */
	pan_song(MID, 1, NULL);
	pan_play(x, &cyx);
	double pw = (x[0] + x[1]) / (m[0] + m[1]);

	CHECK(pw > 0.998 && pw < 1.002 && x[0] > 2.0 * x[1]);
	printf("  pan: stereo balance exact; mono point +3 dB at the end, power %.4f at -16/31\n", pw);

	/* a macro target: slot param 3, 128 = no change .. 255 = +1 (Function + fader 1) */
	static const uint8_t mac[25] = {0x05, 0x4C, 0x00, 128, 255, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0,
					0xC0, 0, 0, 0, 0xC0, 0, 0, 0, 0xC0, 0, 0, 0};

	pan_song(LEFT, 0, mac);
	pan_play(x, &cyx);
	CHECK(E.slot[0].pan == -1.0f);
	key(ENG_FN, true);
	run(5);
	fader(0, 0);
	run(50);
	fader(0, 1023);
	run(400);
	key(ENG_FN, false);
	run(50);
	CHECK(E.slot[0].pan == 1.0f); /* -1 + 2 */
	double r0 = 0.0;

	for (int b = 0; b < 100; b++) {
		step();
		for (int i = 0; i < ENG_BLOCK; i++) {
			r0 += (double)out[2 * i] * out[2 * i];
		}
	}
	CHECK(r0 == 0.0);

	/* a lane bound to pan, slot 1, a flat top shape at full depth: +1 */
	pan_song(C0, 0, NULL);
	setup(3, 65536);
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_PAN, 0, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0));
	eng_lanes_set(&E, set_seal());
	CHECK(E.lane[0].on);
	faders(1023, 0, 0, 0);
	run(100);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(100);
	CHECK(E.slot[0].pan == 1.0f);
	set_lane(0, LANE(ENG_LS_SHAPE, 2, 8, ENG_LB_PAN, ENG_SLOTS, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	eng_lanes_set(&E, set_seal()); /* all slots: valid (another set: reloads on the next song) */
	memset(setrec, 0, sizeof(setrec));
	eng_lanes_set(&E, NULL);
	img[197] = 0;
	memset(img + 505, 0, 3);
	memset(img + 392, 0, 25);
	make_song(0, 120, 0);
	printf("  pan: macro target -1 -> +1 (right only), lane +1\n");
}

/* Song 0's hot cue k (1-7) at beat b (header 36-47, 13 bits each: beat + 1, 0 = none). */
static void hc_put(int k, int beat)
{
	int bit = 13 * (k - 1);
	uint32_t v = (uint32_t)(beat + 1) << bit % 8;

	for (int i = 0; i < 3 && bit / 8 + i < 12; i++) {
		img[36 + bit / 8 + i] |= (uint8_t)(v >> 8 * i);
	}
	le32(img + 508, eng_crc32(img, 508));
}

/* A hot cue on a baked speed's tracks (x 0.75): the jump lands on the cue's place in the song,
 * the track's frame of it, on its grid point, with no nack and no underrun.
 */
static void test_speed_baked_cue(void)
{
	spd_song(0x04);
	hc_put(1, 4);
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	spd_tap(ENG_RWD);
	play_from_start();
	run_to(18 * 8000 + 2000); /* 40 ms past a 1/16 point of the 90 BPM the song has now: past the late window */
	CHECK(E.tl[0].bstep == -1 && E.tl[0].S == E.M);
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run_to(19 * 8000 - ENG_BLOCK);
	CHECK(E.tl[0].S > 140000 && E.npend == 1); /* not yet: on the snap grid */
	run_to(19 * 8000 + ENG_BLOCK);
	int64_t past = E.tl[0].S * 3 / 4 - 4 * 24000; /* the song's frames past the cue */

	CHECK(past >= 0 && past <= 2 * ENG_BLOCK && E.npend == 0);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(300);
	CHECK(E.tl[0].bstep == -1 && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
	make_songs();
}

/* Function + Track pad modes (set byte 164) and the rocker settings (165, 166). */
/* The granular mode (set byte 164 = 7): granular on the master mix under Function. */
#define GM_X 0xFF, 0, 0, 0
/* a plain map for the tests of the mode's mechanics: fader 2 = mix and spread, fader 3 = size
 * with feedback over the upper half (the default map: test_grain_cloud)
 */
static void gr_plain(void)
{
	memset(E.cfg.gmac, 0, sizeof(E.cfg.gmac));
	memcpy(E.cfg.gmac[1], (uint8_t[ENG_GM_REC]){1, ENG_GP_MIX, 0, 0, 255, ENG_GP_SPREAD, 0, 0, 255, GM_X, GM_X, GM_X, GM_X, GM_X, GM_X, GM_X, GM_X}, ENG_GM_REC);
	memcpy(E.cfg.gmac[2], (uint8_t[ENG_GM_REC]){1, ENG_GP_SIZE, 0, 0, 255, ENG_GP_FEEDBACK, 0x20, 0, 204, GM_X, GM_X, GM_X, GM_X, GM_X, GM_X, GM_X, GM_X}, ENG_GM_REC);
}

static void gr_setup(void)
{
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	gr_plain();
	E.cfg.ghold = 1; /* Track 4 = the freeze (leave the song) */
	play_from_start();
	run_to(60000); /* 1.25 s: the window has rolled once */
	key(ENG_FN, true);
	step();
}

/* a Track key under Function: tapped, and the rail freeze's thaw over (the next read is a move) */
static void gr_tap(int k)
{
	key(k, true);
	run(5);
	key(k, false);
	no_thaw();
}

static void test_grain_mode(void)
{
	const struct eng_inst *x = &E.fx[ENG_FX_GRAIN];
	const uint8_t *b = (const uint8_t *)E.grain.buf;
	uint32_t n0, w0;
	int nz = 0;

	gr_setup();
	/* the window rolls while the set plays, at the history's cost; nothing is latched */
	for (int i = 0; i < FX_GRAIN_LEN; i++) {
		nz += b[i] != b[0];
	}
	CHECK(x->tgt < 0 && nz > FX_GRAIN_LEN / 2 && !E.gr.in && E.gr.mark < 0);
	w0 = E.grain.w;
	run(10);
	CHECK(E.grain.w == (w0 + 10 * 48) % FX_GRAIN_LEN);
	n0 = E.nacks;
	gr_tap(ENG_T1); /* an action with no grains to act on: the double flash */
	CHECK(E.nacks == n0 + 1 && !E.gr.act);
	/* fader 2 = the macro: off its bottom, granular latches on the master over the window as
	 * it is; the slot's flavor macro does not move; the song plays on, nothing is marked
	 */
	int64_t lag = E.M - E.tl[0].S;

	fader(1, 600);
	run(30);
	nz = 0;
	for (int i = 0; i < FX_GRAIN_LEN; i++) {
		nz += b[i] != b[0];
	}
	CHECK(x->tgt == ENG_TGT_MASTER && x->on && x->egn == 10 && E.gr.in && nz > FX_GRAIN_LEN / 2);
	CHECK(E.gr.v[ENG_GR_MACRO] == 150 && E.slot[1].mac.tgt == 0.0f && E.grain.wet > 0.5f);
	CHECK(!E.grain.frozen && E.grain.rate == 0.5f && E.gr.mark < 0 && E.slot[0].mute.tgt == 1.0f);
	int live = 0;

	for (int k = 0; k < FX_GRAIN_N; k++) {
		live += E.grain.g[k].left > 0;
	}
	CHECK(live >= 1); /* the cloud sounds */
	/* fader 1 = the playhead: the top reads at the write head, the bottom a window back */
	w0 = E.grain.w;
	CHECK(E.grain.c > (float)w0 - 100.0f && E.grain.c <= (float)w0);
	fader(0, 0);
	run(2);
	float back = (float)E.grain.w - E.grain.c;

	back += back < 0.0f ? (float)FX_GRAIN_LEN : 0.0f;
	CHECK(E.gr.v[ENG_GR_HEAD] == 0 && back > FX_GRAIN_LEN - 300.0f && back < (float)FX_GRAIN_LEN);
	/* fader 3: size (10 ms at the bottom); fader 4 by a set's map: pitch (+24 semitones at the top) */
	memcpy(E.cfg.gmac[3], (uint8_t[ENG_GM_REC]){1, ENG_GP_PITCH, 0, 0, 255, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	fader(2, 0);
	fader(3, 900);
	fader(3, 1023);
	run(2);
	CHECK(E.grain.len >= 478 && E.grain.len <= 481 && E.grain.inc > 131000 && E.grain.inc < 131144);
	fader(2, 500); /* (the lower half: size alone; the upper half adds feedback) */
	fader(3, 512);
	run(2);
	uint32_t len = E.grain.len, inc = E.grain.inc;

	CHECK(len > 2000 && inc == 32768);
	/* Track 1 held = stutter, on the snap grid: 20 ms grains, all wet, fed back; let go: back */
	run_to((E.M / 6000 + 1) * 6000 + 2000);
	int64_t pt = (E.M / 6000 + 1) * 6000;

	key(ENG_T1, true);
	step();
	CHECK(!E.gr.act && E.npend == 1);
	run_to(pt + 2 * ENG_BLOCK);
	CHECK(E.gr.act == 1 && E.grain.len < 1500 && E.grain.wet > 0.99f && E.grain.fbg > 0.8f && E.led[0] == 1023);
	run_to(pt + 3000);
	key(ENG_T1, false);
	run_to(pt + 6000 + 2 * ENG_BLOCK);
	CHECK(!E.gr.act && E.grain.len == len && E.grain.fbg == 0.0f && E.grain.wet < 0.99f);
	/* fader 3's upper half feeds the grains back */
	fader(2, 1023);
	run(2);
	CHECK(E.grain.fbg > 0.7f);
	fader(2, 500);
	run(2);
	CHECK(E.grain.fbg == 0.0f);
	/* Track 2 = ring swell: the band bank all wet, a long decay; Track 3 = crush: tape color on
	 * the master, admitted; both gone at the release
	 */
	E.cfg.snap_on = ENG_SNAP_OFF;
	key(ENG_T2, true);
	run(2);
	CHECK(E.gr.act == 2 && E.gr.bon && E.gr.p[ENG_GP_BANK + ENG_BK_WET] == 255 && E.bank.decay > 0.97f);
	key(ENG_T2, false);
	run(2);
	CHECK(!E.gr.act && !E.gr.bon);
	key(ENG_T3, true);
	run(2);
	CHECK(E.gr.act == 4 && E.gr.con && E.grain.inc == inc && E.fx[ENG_FX_COLOR].tgt == ENG_TGT_MASTER && E.color[0].crush > 0.5f);
	key(ENG_T3, false);
	run(14);
	CHECK(!E.gr.act && !E.gr.con && E.fx[ENG_FX_COLOR].tgt < 0 && E.nacks == n0 + 1);
	/* a set's action, latched: Track 1 toggles the echo-verb on the master; a bipolar fader 4:
	 * pitch level at its center, an octave down at the bottom
	 */
	memcpy(E.cfg.gmac[4], (uint8_t[ENG_GM_REC]){3, ENG_GP_VERB, 0, 0, 200, ENG_GP_VERB + 1, 0, 0, 230, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	memcpy(E.cfg.gmac[3], (uint8_t[ENG_GM_REC]){3, ENG_GP_PITCH, 0, 128, 192, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	gr_tap(ENG_T1);
	run(2);
	CHECK(E.gr.lat == 1 && !E.gr.act && E.gr.von && E.fx[ENG_FX_VERB].tgt == ENG_TGT_MASTER && E.verb.decay > 0.89f);
	fader(3, 600);
	fader(3, 512);
	run(2);
	CHECK(E.grain.inc == inc);
	fader(3, 0);
	run(2);
	CHECK(E.gr.p[ENG_GP_PITCH] == 64 && E.grain.inc == inc / 2);
	fader(3, 1023);
	run(2);
	CHECK(E.gr.p[ENG_GP_PITCH] == 192 && E.grain.inc == 2 * inc);
	fader(3, 512);
	gr_tap(ENG_T1);
	run(14);
	CHECK(!E.gr.lat && !E.gr.von && E.fx[ENG_FX_VERB].tgt < 0 && E.nacks == n0 + 1);
	gr_plain();
	no_thaw();
	no_thaw();
	/* the macro back at its bottom: 20 ms out, bypassed, the window rolls on; the song never moved */
	fader(1, 0);
	run(12);
	w0 = E.grain.w;
	run(2);
	CHECK(x->tgt < 0 && !E.gr.in && E.gr.mark < 0 && E.grain.w == (w0 + 96) % FX_GRAIN_LEN);
	CHECK(E.tl[0].S == E.M - lag);
	/* no room: the double flash, once; the macro stays out until it has been at its bottom */
	E.cfg.cost[ENG_CY_OVERHEAD] += eng_fx_budget(&E) - eng_fx_cycles(&E) - 100;
	n0 = E.nacks;
	fader(1, 500);
	run(2);
	fader(1, 700);
	run(2);
	CHECK(E.nacks == n0 + 1 && x->tgt < 0 && !E.gr.in);
	E.cfg.cost[ENG_CY_OVERHEAD] -= 400;
	fader(1, 800);
	run(2);
	CHECK(x->tgt < 0);
	fader(1, 0);
	run(2);
	fader(1, 800);
	run(2);
	CHECK(E.nacks == n0 + 1 && x->tgt == ENG_TGT_MASTER && E.gr.in);
	/* the CPU guard takes the band bank (fader 4 has it up; its ladder's steps first), then the
	 * grains: the mode lets go, the macro waits at its bottom
	 */
	CHECK(E.gr.bon);
	guard_ladder();
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(!E.gr.bon && E.gr.bref && E.gr.in && x->tgt == ENG_TGT_MASTER);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(x->tgt < 0 && !E.gr.in);
	fader(1, 900);
	run(2);
	CHECK(x->tgt < 0);
	key(ENG_FN, false);
	run(2);
	CHECK(E.ctx == 0 && !E.gr.hold);
}

/* The freeze (Track 4) marks the song at its bar; off, the song resumes from the marker on the
 * next bar line, grains off.
 */
/* The band bank on the grains: its wet off 0 admits it at ENG_BANK_CY (not halved: it runs at
 * 24 kHz at either rate), on the lead's key; refused, the double flash and out until the wet was
 * back at 0; it goes with the grains.
 */
static void test_grain_bank(void)
{
	uint32_t n0;
	int c0;

	gr_setup();
	/* a set's map: fader 3 the waves' rate, fader 4 the bank's wet */
	memcpy(E.cfg.gmac[2], (uint8_t[ENG_GM_REC]){1, ENG_GP_BANK + ENG_BK_WRATE, 0, 0, 255, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	memcpy(E.cfg.gmac[3], (uint8_t[ENG_GM_REC]){1, ENG_GP_BANK + ENG_BK_WET, 0, 0, 255, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	fader(3, 800); /* no grains yet: nothing runs, nothing is charged */
	run(1);
	CHECK(!E.gr.bon && E.gr.v[3] == 200);
	fader(3, 0);
	fader(1, 600);
	run(30);
	c0 = eng_fx_cycles(&E);
	n0 = E.nacks;
	CHECK(E.gr.in && !E.gr.bon && E.bank.w1 == 0.0f && E.grain.tap == NULL);
	fader(3, 800);
	run(1);
	CHECK(E.gr.p[ENG_GP_BANK + ENG_BK_WET] == 200 && E.gr.bon && eng_fx_cycles(&E) == c0 + ENG_BANK_CY && E.nacks == n0);
	run(100);
	CHECK(E.bank.w1 > 0.78f && E.bank.peak > 0.0f && E.bank.peak == E.bank.peak && E.grain.tap == E.bank.in);
	CHECK(E.gr.bkey == (uint8_t)(E.tl[0].song.key | (E.tl[0].song.nokey ? 0x40 : 0)) && E.bank.decay > 0.55f);
	/* the waves: free below 128, locked to the bar from it (a turn a beat at 192) */
	fader(2, 770);
	run(2);
	float p0 = E.bank.ph;

	run(6000 / ENG_BLOCK); /* a quarter of the song's beat (24000 frames) */
	float d = E.bank.ph - p0;

	d += d < 0.0f ? 1.0f : 0.0f;
	CHECK(d > 0.2f && d < 0.3f);
	/* the wet back at 0: off, its cycles back; one block on its wet is gone */
	fader(3, 0);
	run(1);
	CHECK(!E.gr.bon && eng_fx_cycles(&E) == c0);
	run(2);
	CHECK(E.bank.w1 == 0.0f && E.grain.tap == NULL);
	/* no room, at the bottom of its ladder either (65 less): refused with the double flash, the
	 * grains play on; out until back at 0
	 */
	uint16_t lim = E.cfg.cost[ENG_CY_LIMIT];

	E.cfg.cost[ENG_CY_LIMIT] = (uint16_t)(lim + eng_fx_budget(&E) - c0 - ENG_BANK_CY + 66);
	fader(3, 800);
	run(1);
	CHECK(!E.gr.bon && E.gr.bref && E.nacks == n0 + 1 && E.gr.in);
	E.cfg.cost[ENG_CY_LIMIT] = lim;
	fader(3, 840);
	run(1);
	CHECK(!E.gr.bon && E.nacks == n0 + 1);
	fader(3, 0);
	run(1);
	fader(3, 840);
	run(1);
	CHECK(E.gr.bon && !E.gr.bref && E.nacks == n0 + 1);
	/* the grains go (the macro at its bottom): the bank with them */
	run(5);
	fader(1, 0);
	run(2);
	CHECK(!E.gr.in && !E.gr.bon);
	run(30);
	CHECK(E.bank.w1 == 0.0f && E.fx[ENG_FX_GRAIN].tgt < 0 && eng_fx_cycles(&E) < c0);
	fader(1, 600); /* ... and back with them: its wet is still up */
	run(2);
	CHECK(E.gr.in && E.gr.bon);
}

/* A granular set puts the grains first when the CPU is short. Asked for with no room, the
 * grains (and what the map turns on) take back the stems' effects, the dearest first, and come
 * in when its fade is over; with every stem dry and still no room: the double flash. A stem
 * the hand cuts frees its cycles: the bank refused with 4 stems playing fits with two cut. The
 * guard's order: the stems' effects, the band bank, the echo-verb, tape color, the grains.
 */
static void test_grain_first(void)
{
	const struct eng_inst *x = &E.fx[ENG_FX_GRAIN], *c = &E.fx[ENG_FX_COLOR], *w = &E.fx[ENG_FX_WAH];
	uint32_t n0, f0;

	/* admission: tape color on slot 1 is taken back for the grains */
	gr_setup();
	CHECK(eng_fx_latch(&E, ENG_FX_COLOR, 0) && eng_fx_latch(&E, ENG_FX_WAH, 1));
	run(15);
	E.cfg.cost[ENG_CY_OVERHEAD] += eng_fx_budget(&E) - eng_fx_cycles(&E) - 200;
	n0 = E.nacks;
	f0 = E.cpu_fades;
	fader(1, 600);
	run(2);
	CHECK(!E.gr.in && x->tgt < 0 && !c->on && c->guard && w->on && E.nacks == n0 && E.cpu_fades == f0 + 1);
	run(20);
	CHECK(E.gr.in && x->tgt == ENG_TGT_MASTER && c->tgt < 0 && w->on && E.nacks == n0 && E.cpu_fades == f0 + 1);
	CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
	/* it does not come back by itself */
	fader(1, 0);
	run(30);
	CHECK(!E.gr.in && c->tgt < 0);
	/* every stem dry (the wah goes first) and still no room: the double flash, once */
	E.cfg.cost[ENG_CY_OVERHEAD] += eng_fx_budget(&E) - eng_fx_cycles(&E) - 100;
	fader(1, 600);
	run(30);
	CHECK(!E.gr.in && w->tgt < 0 && E.nacks == n0 + 1 && (E.gr.ref & 2u));
	fader(1, 700);
	run(2);
	CHECK(E.nacks == n0 + 1);
	/* 4 stems playing, room for the grains and 50 more (the 48 kHz song on the device): the
	 * band bank is refused; two slots cut by hand and it fits
	 */
	gr_setup();
	E.cfg.cost[ENG_CY_VOICE] = E.cfg.cost[ENG_CY_RESAMPLE] = 95; /* the device's table */
	E.cfg.cost[ENG_CY_CUT] = 10;
	fader(1, 600);
	run(30);
	E.cfg.cost[ENG_CY_OVERHEAD] += eng_fx_budget(&E) - eng_fx_cycles(&E) - 50;
	n0 = E.nacks;
	fader(3, 300);
	run(2);
	CHECK(E.gr.in && !E.gr.bon && E.gr.bref && E.nacks == n0 + 1);
	fader(3, 0);
	run(2);
	key(ENG_FN, false);
	run(2);
	tap(ENG_T1);
	tap(ENG_T2);
	run(30);
	CHECK(E.slot[0].cut && E.slot[1].cut && E.gr.in);
	key(ENG_FN, true);
	run(5);
	no_thaw();
	fader(3, 200);
	run(2);
	fader(3, 300);
	run(2);
	CHECK(E.gr.bon && !E.gr.bref && E.nacks == n0 + 1 && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	/* the guard's order */
	gr_setup();
	E.cfg.snap_on = ENG_SNAP_OFF;
	memcpy(E.cfg.gmac[4], (uint8_t[ENG_GM_REC]){3, ENG_GP_VERB, 0, 0, 200, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	memcpy(E.cfg.gmac[5], (uint8_t[ENG_GM_REC]){3, ENG_GP_COLOR, 0, 0, 200, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
	E.cfg.cost[ENG_CY_OVERHEAD] = 0; /* room for all of it */
	E.cfg.cost[ENG_CY_VERB] = 100;
	E.cfg.cost[ENG_CY_COLOR] = 75;
	fader(1, 600);
	run(30);
	fader(3, 300);
	run(2);
	gr_tap(ENG_T1);
	gr_tap(ENG_T2);
	CHECK(eng_fx_latch(&E, ENG_FX_WAH, 1));
	run(15);
	CHECK(E.gr.in && E.gr.bon && E.gr.von && E.gr.con && w->on);
	guard_ladder();
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(w->tgt < 0 && E.gr.bon && E.gr.von && E.gr.con && E.gr.in);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(!E.gr.bon && E.gr.von && E.gr.con && E.gr.in);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(!E.gr.von && E.fx[ENG_FX_VERB].tgt < 0 && E.gr.con && E.gr.in);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(!E.gr.con && c->tgt < 0 && E.gr.in && x->on);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(!E.gr.in && x->tgt < 0);
	n0 = E.nacks;
	run(30);
	CHECK(E.nacks == n0 && E.slot[0].mute.tgt == 1.0f); /* nothing asks again by itself; no slot was cut */
	key(ENG_FN, false);
	run(2);
	/* an action that lands on the snap grid (from inside the mix): tape color is set before it
	 * runs, its state stays numbers
	 */
	gr_setup();
	fader(1, 600);
	run(30);
	run_to((E.M / 6000 + 1) * 6000 + 2000);
	key(ENG_T3, true);
	step();
	CHECK(!E.gr.act && E.npend == 1);
	run_to((E.M / 6000 + 1) * 6000 + 4 * ENG_BLOCK);
	CHECK(E.gr.act == 4 && E.gr.con && E.color[0].slope > 0.0f && E.color[0].dc[0] == E.color[0].dc[0]);
	key(ENG_T3, false);
	key(ENG_FN, false);
	run(100);
}

/* The default map's granulate macro, fader 2: from a light echo (the read point a fixed way
 * behind the newest audio) to the wash: the scan slows, so the read point falls behind, turns
 * around at the window's oldest audio and comes back, never past the write head; the grains
 * grow, spread, feed back, the echo-verb comes in. The mix stays in the model and unclipped.
 */
static void test_grain_cloud(void)
{
	float max = (float)(FX_GRAIN_LEN - 2 * FX_GRAIN_BLK), lo = 1e9f, hi = -1.0f, was, jump = 0.0f;
	int turns = 0, clip = 0, over = 0, most = 0, up = 0, born = 0;
	uint32_t left[FX_GRAIN_N] = {0};
	double sum = 0.0;
	bool back = false;

	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	play_from_start();
	run_to(60000);
	key(ENG_FN, true);
	run(5);
	no_thaw();
	fader(1, 100);
	run(2);
	fader(1, 200); /* the light end: short grains at the song's speed, a fixed way behind */
	run(100);
	CHECK(E.gr.in && E.gr.p[ENG_GP_SCAN] > 200 && E.gr.p[ENG_GP_SIZE] < 110 && !E.gr.von && !E.gr.p[ENG_GP_REV]);
	CHECK(E.grain.ov >= 4 && E.grain.ov <= 5);
	fader(1, 1023);
	run(2);
	CHECK(E.gr.p[ENG_GP_SCAN] == 46 && E.gr.p[ENG_GP_SIZE] == 242 && E.gr.p[ENG_GP_SPREAD] == 199 &&
	      E.gr.p[ENG_GP_FEEDBACK] == 128 && E.gr.p[ENG_GP_REV] == 64 && E.gr.p[ENG_GP_DRIFT] == 128 && E.gr.von);
	/* the wash: 4 long grains at once, a new one every 0.2 s (jittered), none at another note
	 * (the spread stays below its shimmer), all wet, the echo-verb darker, the window kept
	 */
	CHECK(E.gr.p[ENG_GP_DENS] == 109 && E.grain.ov == 4 && E.grain.iv == E.grain.len / 4 && E.gr.p[ENG_GP_OCT] == 0);
	CHECK(E.grain.len > 0.75f * 48000 && E.grain.iv > 0.18f * 48000 && E.grain.iv < 0.22f * 48000);
	CHECK(E.grain.spread < 0.8f && E.grain.poct == 0.0f && E.grain.dry < 0.001f && E.grain.wet > 0.999f);
	CHECK(E.gr.p[ENG_GP_KEEP] == 217 && E.grain.kg > 0.9f && E.grain.kg < 0.975f && E.gr.p[ENG_GP_VERB + 2] == 90);
	CHECK(E.grain.prev > 0.24f && E.grain.prev < 0.26f);
	was = E.gr.lag;
	for (int i = 0; i < 4000; i++) { /* 8 s: the window is 1.02 s, the scan 0.18x */
		step();
		float d = (float)E.grain.w - E.grain.c;

		d += d < 0.0f ? (float)FX_GRAIN_LEN : 0.0f;
		lo = d < lo ? d : lo;
		hi = d > hi ? d : hi;
		turns += E.gr.lback != back;
		back = E.gr.lback;
		jump = fabsf(E.gr.lag - was) > jump ? fabsf(E.gr.lag - was) : jump;
		was = E.gr.lag;
		over += eng_fx_cycles(&E) > eng_fx_budget(&E);
		for (int k = 0; k < 2 * ENG_BLOCK; k++) {
			clip += out[k] == 32767 || out[k] == -32768;
		}
		int live = 0;

		for (int k = 0; k < FX_GRAIN_N; k++) {
			live += E.grain.g[k].left > 0;
		}
		most = live > most ? live : most;
		sum += live;
		for (int k = 0; k < FX_GRAIN_N; k++) { /* no grain above the song's pitch by more than the detune */
			up += E.grain.g[k].left && E.grain.g[k].inc > E.grain.inc + E.grain.inc / 32;
			born += E.grain.g[k].left > left[k];
			left[k] = E.grain.g[k].left;
		}
	}
	printf("  grain cloud: at the wash end %.1f grains sound at once on average, %d at most\n", sum / 4000.0, most);
	printf("  grain cloud: %.1f new grains a second\n", born / 8.0);
	CHECK(most <= 6 && sum / 4000.0 > 3.0 && sum / 4000.0 < 4.6 && up == 0 && born >= 3 * 8 && born <= 7 * 8);
	/* (0.82 x 48 samples a block: an end every ~1.2 s) */
	CHECK(turns >= 5 && turns <= 8 && jump < 48.0f && lo >= 0.0f && hi <= max + FX_GRAIN_BLK && hi > 0.9f * max); /* (the block just written: + 48) */
	CHECK(clip == 0 && over == 0 && E.playing);
	fader(1, 0);
	run(30);
	CHECK(!E.gr.in && !E.gr.von);
	key(ENG_FN, false);
	run(2);
}

/* The owner's hands-on case: a lo-fi song (4 stems at 24 kHz), a granular set from its record,
 * the default map, the grains up on fader 2 under Function, then Function + Track 1, 2, 3, in
 * the normal state, after Function was let go and pressed again, and with the song held (the
 * loop): each action is taken (no double flash) and what it turns on is in the model.
 */
static void test_grain_acts_lofi(void)
{
	for (int var = 0; var < 3; var++) {
		uint32_t n0;

		lofi_sh = 1;
		lofi_half = true; /* the mix at 24 kHz, as the device runs it */
		make_song(0, 120, 0);
		setup(0, 65536);
		memset(setrec, 0, sizeof(setrec));
		setrec[164] = 7;
		eng_lanes_set(&E, set_seal());
		E.cfg.snap_on = ENG_SNAP_OFF;
		play_from_start();
		run_to(60000);
		key(ENG_FN, true);
		run(5);
		no_thaw();
		fader(1, 300);
		run(2);
		fader(1, 500);
		run(50);
		CHECK(E.gr.in && eng_hs(&E));
		if (var == 1) {
			key(ENG_FN, false);
			run(100);
			key(ENG_FN, true);
			run(20);
		} else if (var == 2) {
			gr_tap(ENG_T4);
			run(1500);
			CHECK(E.gr.lp && E.loop_on);
		}
		n0 = E.nacks;
		for (int k = 0; k < 3; k++) {
			key(ENG_T1 + k, true);
			run(20);
			CHECK(E.gr.act == 1u << k && E.nacks == n0 && eng_fx_cycles(&E) <= eng_fx_budget(&E));
			CHECK(k != 1 || E.gr.bon);
			CHECK(k != 2 || E.gr.con);
			key(ENG_T1 + k, false);
			run(20);
			CHECK(!E.gr.act && E.gr.in);
		}
		key(ENG_FN, false);
		run(5);
	}
	lofi_sh = 0;
	lofi_half = false;
	make_song(0, 120, 0);
	memset(setrec, 0, sizeof(setrec));
}

/* The brake lift: in a granular set Function + rwd held brakes the song whatever the set's
 * brake option says, the grains and what the layer turned on end with it, and at the release
 * the dry mix is back at the song's place; a tap is the song speed, not a brake.
 */
static void test_grain_brake_lift(void)
{
	gr_setup();
	E.cfg.fn_brake = false; /* (the set's option is off: a granular set brakes all the same) */
	no_thaw();
	fader(1, 100);
	run(2);
	fader(1, 1023);
	run(600);
	CHECK(E.gr.in && E.fx[ENG_FX_GRAIN].tgt == ENG_TGT_MASTER);
	key(ENG_RWD, true);
	run(100);
	CHECK(!E.tape); /* a tap's time: no brake yet */
	run(700);
	CHECK(E.tape && E.tape_v == 0.0f);
	key(ENG_RWD, false);
	run(600);
	key(ENG_FN, false);
	run(600);
	CHECK(!E.tape && E.tape_v == 1.0f && E.spd_i == 0);
	CHECK(!E.gr.in && E.fx[ENG_FX_GRAIN].tgt < 0 && !E.loop_on);
	for (int n = 0; n < 4; n++) {
		CHECK(!E.slot[n].cut && E.slot[n].mute.tgt == 1.0f && E.voice[E.slot[n].va].ipos == E.tl[0].S);
	}
	CHECK(E.underruns == 0);
}

/* The mode's layer latched: two clean Function taps and the faders and the Track keys are the
 * mode's with no Function held (the Play row lit, the beat a dark step), until two more. The
 * home layer's volumes wait for their faders. Function held still does what it does (Function
 * + Play held 1 s: the stop); one tap, a tap with a key or a fader ride between, or a set that
 * is not granular: no latch. A jam's start lets the layer go.
 */
static void fn_tap(void)
{
	key(ENG_FN, true);
	run(20);
	key(ENG_FN, false);
	run(20);
}

static void test_grain_latch(void)
{
	uint32_t n0;

	gr_setup();
	key(ENG_FN, false);
	run(300);
	CHECK(!E.gr.layer);
	fn_tap(); /* one tap: nothing */
	run(300);
	CHECK(!E.gr.layer && !E.draw.on);
	fn_tap();
	fn_tap();
	CHECK(E.gr.layer && !E.draw.on && E.ctx == 0);
	CHECK(E.led[4] + E.led[5] + E.led[6] + E.led[7] > 1000); /* the Play row lit */
	/* the faders: a move past the pickup is the mode's; the volume does not move */
	float vol = E.slot[1].vol.tgt;

	no_thaw();
	fader(1, 900);
	run(2);
	fader(1, 600);
	run(30);
	CHECK(E.gr.in && E.gr.v[ENG_GR_MACRO] == 150 && E.slot[1].vol.tgt == vol && E.slot[1].mac.tgt == 0.0f);
	/* the Track keys: 1 the action (held), 4 the hold; no stem is cut, no layer taken */
	E.cfg.snap_on = ENG_SNAP_OFF;
	n0 = E.nacks;
	key(ENG_T1, true);
	run(5);
	CHECK(E.gr.act == 1 && E.ctx == 0 && !E.slot[0].cut && E.nacks == n0);
	fn_tap(); /* a Function tap under a held action: neither ends it nor is a clean tap */
	CHECK(E.gr.act == 1 && E.gr.layer);
	key(ENG_T1, false);
	run(5);
	CHECK(!E.gr.act && E.gr.in);
	gr_tap(ENG_T4);
	run(20);
	CHECK(E.gr.frz && E.slot[0].mute.tgt == 0.0f);
	gr_tap(ENG_T4);
	run(3000);
	CHECK(!E.gr.frz && !E.gr.in && E.slot[0].mute.tgt == 1.0f); /* (the return ends the interlude) */
	/* a tap, a fader ride, a tap: no latch change (and no draw) */
	fn_tap();
	run(300);
	fn_tap();
	fn_tap();
	CHECK(!E.gr.layer && !E.draw.on);
	/* let go: the macro keeps its value, the faders are the volumes again, waiting for a move;
	 * the Track keys cut
	 */
	CHECK(E.slot[1].wait);
	no_thaw();
	fader(1, 500);
	run(2);
	fader(1, 400);
	run(30);
	CHECK(E.gr.v[ENG_GR_MACRO] == 150 && E.slot[1].vol.tgt != vol);
	tap(ENG_T1);
	run(30);
	CHECK(E.slot[0].cut);
	tap(ENG_T1);
	run(30);
	/* latched, Function + Play held 1 s still stops */
	fn_tap();
	fn_tap();
	CHECK(E.gr.layer && E.playing);
	key(ENG_FN, true);
	run(5);
	key(ENG_PLAY, true);
	run(600);
	key(ENG_PLAY, false);
	key(ENG_FN, false);
	run(5);
	CHECK(!E.playing && E.gr.layer);
	fn_tap();
	fn_tap();
	CHECK(!E.gr.layer);
	/* a slow hand: taps of 400 ms, 400 ms apart, latch and let go */
	gr_setup();
	key(ENG_FN, false);
	run(300);
	for (int on = 1; on >= 0; on--) {
		key(ENG_FN, true);
		run(200);
		key(ENG_FN, false);
		run(200);
		CHECK(E.gr.layer == !on && !E.draw.on);
		key(ENG_FN, true);
		run(200);
		CHECK(!E.draw.on);
		key(ENG_FN, false);
		run(2);
		CHECK(E.gr.layer == on && !E.draw.on);
		run(300);
	}
	/* a hand resting on the faders: they move through both taps and the gap (under the
	 * pickup and past it); the latch stands, no lane is drawn
	 */
	uint32_t seq = E.draw.seq;

	for (int on = 1; on >= 0; on--) {
		for (int i = 0; i < 300; i++) {
			if (i == 0 || i == 200) {
				key(ENG_FN, true);
			}
			if (i == 100 || i == 299) {
				key(ENG_FN, false);
			}
			if (i % 7 == 0) {
				fader(0, 500 + i % 5);
				fader(2, 300 + (on ? i / 4 : 75 - i / 4));
			}
			step();
		}
		CHECK(E.gr.layer == on && !E.draw.on && E.draw.seq == seq);
		run(300);
	}
	/* no latch: one long hold with a Track press in it; a tap with a Track press in it and a
	 * tap; a tap and a press with a Track in it; a tap and a press 600 ms after it
	 */
	key(ENG_FN, true);
	run(100);
	tap(ENG_T2);
	run(100);
	key(ENG_FN, false);
	run(300);
	CHECK(!E.gr.layer);
	key(ENG_FN, true);
	run(20);
	tap(ENG_T2);
	key(ENG_FN, false);
	run(50);
	fn_tap();
	CHECK(!E.gr.layer && !E.draw.on);
	run(300);
	fn_tap();
	key(ENG_FN, true);
	run(20);
	tap(ENG_T2);
	CHECK(!E.draw.on);
	key(ENG_FN, false);
	run(300);
	CHECK(!E.gr.layer);
	fn_tap();
	run(280);
	fn_tap();
	CHECK(!E.gr.layer);
	run(300);
	/* a tap and a press held on: once it is no tap (500 ms) it is the draw context */
	fn_tap();
	key(ENG_FN, true);
	run(240);
	CHECK(!E.draw.on);
	run(20);
	CHECK(E.draw.on);
	key(ENG_FN, false);
	run(300);
	CHECK(!E.gr.layer && !E.draw.on);
	printf("  granular latch: taps of 400 ms 400 ms apart, faders moving; a key in a tap, a late or a held press: none\n");
	/* a set that is not granular: two taps are a tap and a draw, as before */
	setup(0, 65536);
	play_from_start();
	run(100);
	fn_tap();
	fn_tap();
	CHECK(!E.gr.layer);
}

/* ---- the baked wash ---- */

/* Song 0 with a baked wash: lo-fi stems (24 kHz) one after the other, then nb bakes and the
 * table's block. The washed stems are 0 and 1, a track a stem and level (stem 0's levels, then stem 1's); track t is
 * stem (t + 2) % 4's blocks: at level 2 of 3 slot 1 plays what slot 4 plays dry, slot 2 what slot 3 does.
 */
#define BK_H ((SBLK + 1) >> 1)
static int bake_grp = 3; /* the washed stems (bits) */
static int bake_stems = 4; /* the songs' stems: the slots after them empty, the wash's tracks after the last one */

static void bake_songs(int nb)
{
	int w = __builtin_popcount((unsigned)bake_grp);

	lofi_sh = 1;
	make_songs();
	lofi_sh = 0;
	for (int i = 0; i < 2 && i < NSONG; i++) { /* songs 0 and 1 */
		uint8_t *h = img + 512 * (size_t)i * SLEN;

		for (int n = 1; n < 4; n++) {
			memmove(h + 512 * (1 + n * BK_H), h + 512 * (1 + n * SBLK), 512 * BK_H);
			le32(h + 48 + 16 * n, 1 + (uint32_t)n * BK_H);
		}
		for (int n = bake_stems; n < 4; n++) {
			le32(h + 48 + 16 * n + 4, 0);
		}
		for (int k = 0; k < w * nb; k++) {
			memcpy(h + 512 * (1 + (bake_stems + k) * BK_H), h + 512 * (1 + ((k + 2) % bake_stems) * BK_H), 512 * BK_H);
		}
		h[499] = (uint8_t)(nb | bake_grp << 4);
		le32(h + 508, eng_crc32(h, 508));
		items[i].blocks = 1 + ((uint32_t)bake_stems + (uint32_t)(w * nb)) * BK_H + 1;
	}
}

static void bk_setup(int nb, bool grain)
{
	lofi_half = true;
	bake_songs(nb);
	setup(0, 65536);
	E.cfg.pads = grain ? ENG_PAD_GRAIN : E.cfg.pads;
	play_from_start();
	run_to(60000);
}

static void bk_done(void)
{
	lofi_half = false;
	make_songs();
}

/* the layer's fader n to v (of 255), past the pickup */
static void bk_fader(int n, int v)
{
	no_thaw();
	fader(n, 0); /* (taken at the bottom: a fader pulled down from where it stood is not, on its way) */
	run(8);
	fader(n, 4 * v);
	run(8);
}

/* the level slot n's voice reads (0: its stem; -1: no voice, or one in a freeze's loop) */
static int bk_at(int n)
{
	return E.slot[n].va < 0 || E.voice[E.slot[n].va].bk & 0x80 ? -1 : E.voice[E.slot[n].va].bk;
}

/* every slot's voice on its song, the washed ones (slots 0 and 1 of a song with bakes) at level lv */
static bool bk_all(int lv)
{
	bool ok = true;

	for (int n = 0; n < 4; n++) {
		const struct eng_voice *v = &E.voice[E.slot[n].va];

		ok = ok && E.slot[n].vb < 0 && !v->under && !v->det && v->ipos == E.tl[v->tl].S &&
		     v->bk == (v->stem < 2 && E.tl[v->tl].song.nbake ? lv : 0);
	}
	return ok;
}

static int bk_voices(void)
{
	int c = 0;

	for (int i = 0; i < ENG_VOICES; i++) {
		c += E.voice[i].tl >= 0;
	}
	return c;
}

/* The header's bakes: a track a washed stem and level. Fader 2 picks the level: once it has rested
 * the washed stems go there one at a time, in the roll order (a stem's new track opened in its
 * slot, crossfaded to once its ring is full: one voice above the slots' at most), and then each
 * slot plays its stem's track, sample for sample, the stems themselves unread; a Track key at home
 * cuts its stem's bake, a home fader levels it; back at the bottom the stems come back in place; a
 * fast sweep opens only the level it ends on. A song baked the old way (a track a level for the
 * whole group) has no bakes.
 */
static void test_bake(void)
{
	static int16_t want[50][ENG_BLOCK * 2];
	struct eng_song s;
	int seen = 0, same = 0, first = -1, vmax = 0, t0 = 0, t1 = 0, pk = 0;

	bake_songs(3);
	CHECK(eng_song_parse(img, LBA0, items[0].blocks, &s) == 0 && s.nbake == 3 && s.bgrp == 3 &&
	      s.blen == BK_H && s.bake == LBA0 + 1 + 4 * BK_H);
	CHECK(eng_song_parse(img, LBA0, items[0].blocks + 1, &s) == 0 && !s.nbake); /* not its tracks of one length */
	CHECK(eng_song_parse(img, LBA0, 1 + (4 + 3) * BK_H + 1, &s) == 0 && !s.nbake); /* 3 tracks for 2 stems: the old way */
	{ /* the baked speeds (byte 199): every stem and every wash track at a step, after the wash's tracks, from the header alone */
		uint8_t h[512];
		uint32_t one, all = 0;

		CHECK(eng_song_parse(img, LBA0, items[0].blocks, &s) == 0 && !s.spd);
		memcpy(h, img, 512);
		h[199] = 0x88; /* step 1, pitch kept */
		le32(h + 508, eng_crc32(h, 508));
		for (int i = 0; i < 4; i++) {
			one = eng_spd_blocks(&s, i, 1);
			CHECK(one == (((uint64_t)((s.frames + (1u << s.stem[i].sh) - 1) >> s.stem[i].sh) * 65536 + 87380) / 87381 +
				      ENG_FPB - 1) / ENG_FPB && one < s.stem[i].blocks);
			CHECK(eng_spd_blocks(&s, i, -3) >= 2 * s.stem[i].blocks - 1);
			all += one;
		}
		CHECK(eng_spd_wblocks(&s, 1) == (((uint64_t)((s.frames + 1) >> 1) * 65536 + 87380) / 87381 + ENG_FPB - 1) / ENG_FPB);
		all += 6 * eng_spd_wblocks(&s, 1); /* the 6 wash tracks again at the step */
		uint32_t pad = all % 6 == 0; /* ... and the empty block where the speeds' blocks divide by them */

		CHECK(eng_song_parse(h, LBA0, items[0].blocks + all + pad, &s) == 0 && s.spd == 0x88 && s.nbake == 3 &&
		      s.blen == BK_H && s.bake == LBA0 + 1 + 4 * BK_H && eng_spd_lba(&s) == s.bake + 6 * BK_H);
		/* found whole or not at all: no room for the speed tracks; a block short; a block over */
		CHECK(eng_song_parse(h, LBA0, 1 + 4 * BK_H + all, &s) == 0 && !s.spd && !s.nbake);
		CHECK(eng_song_parse(h, LBA0, items[0].blocks + all + pad - 1, &s) == 0 && !s.spd && !s.nbake);
		CHECK(eng_song_parse(h, LBA0, items[0].blocks + all + pad + 1, &s) == 0 && !s.spd && !s.nbake);
		/* three steps: 36 tracks, a table of 2 blocks; the pad where the speeds' blocks and the table's second divide */
		uint32_t three = 0, dry = 0;

		for (int k = 0; k < 3; k++) {
			for (int i = 0; i < 4; i++) {
				three += eng_spd_blocks(&s, i, eng_spd_step[k]);
			}
			three += 6 * eng_spd_wblocks(&s, eng_spd_step[k]);
		}
		h[199] = 0x07;
		le32(h + 508, eng_crc32(h, 508));
		pad = (three + 1) % 6 == 0;
		CHECK(eng_song_parse(h, LBA0, items[0].blocks + three + pad + 1, &s) == 0 && s.spd == 0x07 && s.nbake == 3 && s.blen == BK_H);
		CHECK(eng_song_parse(h, LBA0, items[0].blocks + three + pad, &s) == 0 && !s.spd && !s.nbake);
		h[199] = 0x88;
		h[499] = 0; /* speeds and no wash: right after the stems, nothing left over */
		le32(h + 508, eng_crc32(h, 508));
		for (int i = 0; i < 4; i++) {
			dry += eng_spd_blocks(&s, i, 1);
		}
		CHECK(eng_song_parse(h, LBA0, 1 + 4 * BK_H + dry + 1, &s) == 0 && s.spd == 0x88 && !s.nbake &&
		      eng_spd_lba(&s) == LBA0 + 1 + 4 * BK_H);
		CHECK(eng_song_parse(h, LBA0, 1 + 4 * BK_H + dry + 2, &s) == 0 && !s.spd);
	}
	/* the reference: slots 3 and 4 alone, no wash */
	bk_setup(3, false);
	faders(0, 0, 1023, 1023);
	run_to(200000);
	for (int i = 0; i < 50; i++) {
		step();
		memcpy(want[i], out, sizeof(out));
	}
	CHECK(E.bk.tl < 0 && bk_all(0));
	/* the wash: level 2 (stem 0's track: stem 3's blocks, stem 1's: stem 2's) */
	bk_setup(3, true);
	faders(1023, 1023, 0, 0);
	run(10);
	key(ENG_FN, true);
	step();
	CHECK(E.bk.tl == 0 && !E.bk.cur && bk_all(0) && E.grain.w == 0); /* (no rolling window in a bake set) */
	bk_fader(1, 170);
	CHECK(E.bk.want == 2 && !E.bk.st && bk_voices() == 4); /* the fader has to rest first */
	for (int b = 0; b < 600; b++) {
		step();
		first = first < 0 && (E.slot[0].vb >= 0 || E.slot[1].vb >= 0) ? (E.slot[0].vb >= 0 ? 0 : 1) : first;
		vmax = bk_voices() > vmax ? bk_voices() : vmax;
		t0 = !t0 && E.bk.st ? b : t0;
		t1 = !t1 && t0 && !E.bk.st ? b : t1;
		CHECK(b != 40 || (E.bk.to == 2 && E.bk.st && E.slot[0].vb >= 0 && E.voice[E.slot[0].vb].bk == 2 && E.slot[1].vb < 0));
	}
	CHECK(first == 0 && vmax == 5 && t1 > t0 && E.bk.cur == 2 && !E.bk.st && bk_all(2) && E.underruns == 0 && E.nacks == 0);
	CHECK(E.voice[E.slot[0].va].lba == LBA0 + 1 + (4 + 1) * BK_H && E.voice[E.slot[1].va].lba == LBA0 + 1 + (4 + 3 + 1) * BK_H);
	printf("  baked wash: a level change of 2 washed stems takes %d ms (a stem's track opened, %d ms of crossfade, then the next)\n",
	       2 * (t1 - t0), 250 / 2);
	P.lo = LBA0 + 1;
	P.hi = LBA0 + 1 + 2 * BK_H;
	P.hits = 0;
	run_to(200000);
	for (int i = 0; i < 50; i++) {
		step();
		same += !memcmp(want[i], out, sizeof(out));
	}
	CHECK(same == 50);  /* each washed stem plays its track */
	CHECK(P.hits == 0); /* the washed stems are not read */
	P.hi = 0;
	CHECK(E.led[0] < 500 && E.led[1] > 500); /* the layer: Track 2 the wash, on; a device at its bottom dim */
	key(ENG_FN, false);
	run(5);
	CHECK(E.led[0] > 500 && E.led[1] > 500); /* home: a washed stem's LED is its slot's */
	/* at home a Track key cuts its stem's bake, its fader levels it */
	tap(ENG_T1);
	tap(ENG_T2);
	run(100);
	for (int b = 0; b < 50; b++) {
		step();
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			pk = abs(out[i]) > pk ? abs(out[i]) : pk;
		}
	}
	CHECK(pk == 0 && bk_all(2));
	tap(ENG_T1);
	tap(ENG_T2);
	run(100);
	faders(0, 0, 0, 0);
	run(100);
	for (int b = 0; b < 50; b++) {
		step();
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			pk = abs(out[i]) > pk ? abs(out[i]) : pk;
		}
	}
	CHECK(pk == 0);
	faders(1023, 1023, 0, 0);
	run(100);
	for (int b = 0; b < 50; b++) {
		step();
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			pk = abs(out[i]) > pk ? abs(out[i]) : pk;
		}
	}
	CHECK(pk > 100);
	key(ENG_FN, true);
	step();
	/* back to the bottom: the stems, one at a time */
	bk_fader(1, 0);
	run(40);
	CHECK(E.bk.to == 0 && E.bk.st && E.slot[0].vb >= 0 && !E.voice[E.slot[0].vb].bk);
	run(500);
	CHECK(!E.bk.cur && !E.bk.st && bk_all(0) && bk_voices() == 4 && E.underruns == 0);
	/* a sweep to the top in 20 ms: only the level it ends on is opened */
	no_thaw();
	for (int i = 0; i <= 10; i++) {
		fader(1, 102 * i);
		step();
		seen |= E.bk.to > 0 ? 1 << E.bk.to : 0;
	}
	for (int i = 0; i < 500; i++) {
		step();
		seen |= E.bk.to > 0 ? 1 << E.bk.to : 0;
		for (int n = 0; n < 4; n++) {
			seen |= bk_at(n) > 0 ? 1 << bk_at(n) : 0;
		}
	}
	CHECK(seen == 1 << 3 && E.bk.cur == 3 && bk_all(3) && E.underruns == 0);
	printf("  baked wash: 3 levels of 2 washed stems; a level is each stem's track sample for sample, the stems unread; 5 voices at most; a sweep opens one\n");
	bk_done();
}

/* Four washed stems, two levels: the stems go one at a time in the roll order, 5 voices at most
 * (at rest 4, as with no wash); a reversed slot's bake comes in where the slot is; a move with no
 * voice to be had is refused, the level stays.
 */
static void test_bake_four(void)
{
	int order[4] = {-1, -1, -1, -1}, no = 0, vmax = 0, t0 = 0, t1 = 0;

	bake_grp = 15;
	bk_setup(2, true);
	CHECK(E.tl[0].song.nbake == 2 && E.tl[0].song.bgrp == 15);
	key(ENG_FN, true);
	step();
	bk_fader(1, 255);
	for (int b = 0; b < 900; b++) {
		step();
		for (int n = 0; n < 4; n++) {
			if (E.slot[n].vb >= 0 && (!no || order[no - 1] != n) && no < 4) {
				order[no++] = n;
			}
		}
		vmax = bk_voices() > vmax ? bk_voices() : vmax;
		t0 = !t0 && E.bk.st ? b : t0;
		t1 = !t1 && t0 && !E.bk.st ? b : t1;
	}
	CHECK(no == 4 && order[0] == 0 && order[1] == 1 && order[2] == 2 && order[3] == 3 && vmax == 5 && bk_voices() == 4);
	CHECK(E.bk.cur == 2 && !E.bk.st && E.underruns == 0 && E.nacks == 0);
	for (int n = 0; n < 4; n++) {
		CHECK(bk_at(n) == 2 && E.voice[E.slot[n].va].lba == (uint32_t)(LBA0 + 1 + (4 + 2 * n + 1) * BK_H) && E.voice[E.slot[n].va].ipos == E.tl[0].S);
	}
	printf("  baked wash: a level change of 4 washed stems takes %d ms (62 ms of crossfade a stem), 5 voices at most\n", 2 * (t1 - t0));
	/* no voice free: the move down goes in place (never refused: no second voice, a short cut) */
	int held[4], nh = 0;
	uint32_t n0 = E.nacks, r0 = E.refusals;

	for (int i = 0; i < ENG_VOICES; i++) {
		if (E.voice[i].tl < 0) {
			E.voice[i].tl = 0; /* (taken: no blocks, not read) */
			held[nh++] = i;
		}
	}
	bk_fader(1, 0);
	run(100);
	CHECK(E.bk.cur == 0 && !E.bk.st && !E.bk.dip && E.nacks == n0 && E.refusals == r0 && bk_at(0) == 0 && E.underruns == 0);
	for (int i = 0; i < nh; i++) {
		E.voice[held[i]].tl = -1;
	}
	bk_fader(1, 255);
	bk_fader(1, 0);
	run(600);
	CHECK(!E.bk.cur && !E.bk.st && !E.bk.ref && bk_at(0) == 0 && bk_at(3) == 0 && E.underruns == 0);
	/* on its way (a stem has gone, no voice for the next): the rest goes in place, nothing shown */
	bk_fader(1, 255);
	for (int b = 0; b < 400 && !(bk_at(0) == 2 && bk_voices() == 4); b++) {
		step();
	}
	CHECK(E.bk.st == 2 && bk_at(0) == 2 && bk_at(3) == 0 && bk_voices() == 4);
	n0 = E.nacks;
	r0 = E.refusals;
	nh = 0;
	for (int i = 0; i < ENG_VOICES; i++) {
		if (E.voice[i].tl < 0) {
			E.voice[i].tl = 0;
			held[nh++] = i;
		}
	}
	run(300);
	CHECK(E.nacks == n0 && E.refusals == r0 && E.bk.cur == 2 && !E.bk.st && !E.bk.dip && bk_at(1) == 2 && bk_at(3) == 2 && E.underruns == 0);
	for (int i = 0; i < nh; i++) {
		E.voice[held[i]].tl = -1;
	}
	key(ENG_FN, false);
	run(5);
	bk_done();
	bake_grp = 3;
}

/* A speed step while a level move is on its way (four lo-fi washed stems, the device's read rate): the
 * move's next stem asks the read rate for a lo-fi voice's blocks, not a 48 kHz voice's, so what the
 * speed step was admitted beside still fits and the move ends. Then a sweep: speed steps, freezes and
 * fader moves at random during level moves; 2.5 s after the last of them every washed stem is on one
 * level and no move is left open.
 */
#ifndef BK_SWEEP
#define BK_SWEEP 60 /* (more: -DBK_SWEEP=n) */
#endif

/* No move open, and every slot's voice on the wash's level where its song has that stem washed (a
 * slot mixed in from a song with no wash: on its stem).
 */
static bool bk_one_level(void)
{
	for (int n = 0; n < 4; n++) {
		const struct eng_voice *v = E.slot[n].va >= 0 ? &E.voice[E.slot[n].va] : NULL;
		const struct eng_song *s = v ? &E.tl[v->tl].song : NULL;

		if (!v || v->bk != (s->nbake && s->bgrp >> v->stem & 1u ? (E.bk.cur > s->nbake ? s->nbake : E.bk.cur) : 0)) {
			return false;
		}
	}
	return !E.bk.st;
}

static void bk_tap(int k)
{
	key(k, true);
	run(6);
	key(k, false);
	run(14);
}

/* A slot mixed in by hand: fwd held, its fader to the bottom and to the top. */
static void mix_in(int n)
{
	key(ENG_FWD, true);
	step();
	fader(n, 0);
	step();
	fader(n, 1023);
	run(2);
	key(ENG_FWD, false);
	step();
}

static void fn_to(bool dn)
{
	if (dn != (E.ctx == 1)) {
		key(ENG_FN, dn);
		step();
	}
}

/* Track n held with rwd: its half speed toggled at the release. */
static void bk_half(int n)
{
	key(n, true);
	key(ENG_RWD, true);
	run(30);
	key(ENG_RWD, false);
	run(50);
	key(n, false);
	run(4);
}

/* A granular set's song of 4 washed lo-fi stems at the device's read rate, the next song cued,
 * the master record's pool there; Function + fader 2 to the top and the first stem at level 2:
 * a move on its way.
 */
static void bk_moving(void)
{
	bk_setup(2, true);
	E.capacity = 900; /* the device's: 5 lo-fi voices an octave up are 475 of its 540 blocks a second */
	E.cfg.mrec = true;
	E.jam.blk = jst;
	E.jam.room = true;
	cue_next(1);
	fn_to(true);
	bk_fader(1, 255);
	for (int b = 0; b < 400 && bk_at(0) != 2; b++) {
		step();
	}
	CHECK(E.bk.st == 2 && bk_at(0) == 2 && bk_at(3) == 0);
}

/* The control just played inside the move was refused as busy, once; the move ends at level 2. */
static void bk_refused(const char *what, uint32_t n0, bool untouched)
{
	bool ok = E.nacks == n0 + 1 && E.nk.why == ENG_NK_BUSY && untouched;

	fn_to(false);
	run(1250);
	CHECK(ok && E.nacks == n0 + 1 && E.bk.cur == 2 && bk_one_level() && bk_at(0) == 2);
	if (!ok) {
		printf("    not refused as busy: %s (%u nacks, rule %u)\n", what, E.nacks - n0, E.nk.why);
	}
	bk_done();
}

static void test_bake_speed(void)
{
	uint32_t n0;

	bake_grp = 15;
	/* inside a move: what raises the read rate or takes a voice is refused as busy */
	bk_moving();
	n0 = E.nacks;
	bk_tap(ENG_FWD);
	bk_refused("the song speed a step up", n0, E.spd_i == 0 && !E.bpm_steps);

	bk_setup(2, true);
	bk_half(3);
	CHECK(E.slot[3].half);
	bk_done();
	bk_moving();
	E.slot[3].half = true;
	fn_to(false);
	n0 = E.nacks;
	bk_half(3);
	bk_refused("a slot back from half speed", n0, E.slot[3].half);

	bk_moving();
	fn_to(false);
	n0 = E.nacks;
	mix_in(2);
	bk_refused("a mix-in", n0, E.slot[2].vb < 0);

	bk_moving();
	fn_to(false);
	n0 = E.nacks;
	key(ENG_FWD, true);
	step();
	tap(ENG_T3);
	key(ENG_FWD, false);
	bk_refused("a swap", n0, E.slot[2].vb < 0 && E.npend == 0);

	bk_moving();
	fn_to(false);
	n0 = E.nacks;
	take_all(ENG_FWD);
	bk_refused("a take", n0, E.roll == 0 && E.npend == 0);

	bk_moving();
	n0 = E.nacks;
	tap(ENG_PLAY);
	fn_to(false);
	for (int b = 0; b < 100 && E.nacks == n0; b++) { /* (the tap is taken once it is no snap-back hold) */
		step();
	}
	CHECK(E.bk.st);
	bk_refused("the master record", n0, E.jam.mode == ENG_JAM_IDLE && !E.jam.ar);

	/* after the move the speed goes up, and a move at twice the speed fits (a lo-fi voice's reads) */
	bk_moving();
	run(1250);
	n0 = E.nacks;
	for (int i = 0; i < 3; i++) {
		bk_tap(ENG_FWD);
		run(300);
	}
	bk_fader(1, 128);
	run(1250);
	CHECK(E.spd_i == 3 && E.nacks == n0 && E.bk.cur == 1 && bk_one_level() && bk_at(0) == 1);
	/* a speed step before its beat: the move waits for it and begins at the speed it will have */
	bk_tap(ENG_RWD);
	run(600);
	bk_tap(ENG_FWD);
	CHECK(E.bpm_steps);
	bk_fader(1, 255);
	int early = 0;

	for (int b = 0; b < 1250; b++) {
		step();
		early += E.bk.st && E.bpm_steps;
	}
	CHECK(!early && E.spd_i == 3 && E.nacks == n0 && bk_one_level() && bk_at(0) == 2);
	/* the freeze ends with its key, also when rwd goes down in the block fwd comes up */
	key(ENG_FWD, true);
	run(260);
	CHECK(E.bk.frz && bk_at(0) == -1);
	key(ENG_FWD, false);
	key(ENG_RWD, true);
	run(6);
	key(ENG_RWD, false);
	run(1250);
	CHECK(!E.bk.frz && bk_one_level() && bk_at(0) == 2);
	bk_done();

	/* a freeze whose way back has no room is refused: the master record's reserve on top of 4 voices at
	 * x 1.5 leaves less than a voice's reads (it froze, and stayed frozen for good)
	 */
	bk_moving();
	run(1250);
	bk_tap(ENG_FWD);
	run(300);
	bk_tap(ENG_FWD);
	run(300);
	tap(ENG_PLAY);
	fn_to(false);
	run(100);
	CHECK(E.spd_i == 2 && E.jam.ar && bk_one_level());
	fn_to(true);
	n0 = E.nacks;
	key(ENG_FWD, true);
	run(260);
	CHECK(!E.bk.frz && E.nacks == n0 + 1 && E.nk.why == ENG_NK_READ && bk_one_level());
	key(ENG_FWD, false);
	run(20);
	fn_to(false);
	bk_done();

	/* a roll on its way waits for a move, no refusal shown, and ends on the next song */
	bk_setup(2, true);
	E.capacity = 900;
	cue_next(1);
	int j = E.cue, met = 0;

	take_all(ENG_FWD);
	CHECK(E.roll && E.npend);
	n0 = E.nacks;
	run_to((E.M / 96000 + 1) * 96000 - 40 * ENG_BLOCK); /* 40 blocks before the next bar */
	fn_to(true);
	bk_fader(1, 255);
	for (int b = 0; b < 6000 && (E.roll || b < 100); b++) {
		step();
		met += E.roll && E.bk.st;
	}
	fn_to(false);
	run(1250);
	CHECK(met > 20 && E.nacks == n0 && E.lead == j && bk_one_level() && bk_at(0) == 2);
	bk_done();

	/* the card's rate drops inside a move: the rest is refused (shown once), given up after 2 s, and
	 * the stem that went comes down in place (the way down is never refused); the level is asked
	 * again without a nack (6 s: no stem moves), and with the rate back it lands, the fader not touched
	 */
	bk_moving();
	n0 = E.nacks;
	E.capacity = 300;
	run(4000);
	CHECK(E.nacks == n0 + 1 && E.nk.why == ENG_NK_READ && bk_one_level() && E.bk.cur == 0 && E.underruns == 0);
	int still = 0;

	for (int b = 0; b < 3000; b++) {
		step();
		still += bk_one_level() && E.bk.cur == 0 && E.bk.rty;
	}
	CHECK(still == 3000);
	E.capacity = 900;
	run(1250);
	CHECK(E.nacks == n0 + 1 && bk_one_level() && E.bk.cur == 2 && !E.bk.rty && E.underruns == 0);
	fn_to(false);
	bk_done();
	printf("  baked wash: inside a level move the speed up, a slot back from half speed, a mix-in, a swap, a take and the master record are refused as busy; a roll on its way waits; the rate dropped and back: one level\n");
	int bad = 0, first = -1;

	for (int seed = 1; seed <= BK_SWEEP; seed++) {
		uint32_t r = (uint32_t)seed * 2654435761u;

		bk_setup(2, true);
		E.capacity = 900;
		E.cfg.mrec = true;
		E.jam.blk = jst;
		E.jam.room = true;
		for (int i = 0; i < 14; i++) {
			r = r * 1664525u + 1013904223u;
			int a = (int)(r >> 27 & 31u), wait = (int)(r >> 16 & 127u);

			fn_to(a < 16);
			if (a < 6) {
				bk_fader(1, (int)(r >> 8 & 3u) * 85);
			} else if (a < 10) {
				bk_tap(ENG_FWD);
			} else if (a < 12) {
				bk_tap(ENG_RWD);
			} else if (a < 14) { /* the freeze: Function + fwd held */
				key(ENG_FWD, true);
				run(260 + (int)(r >> 12 & 255u));
				key(ENG_FWD, false);
			} else if (a < 16) { /* the master record armed, or stopped */
				tap(ENG_PLAY);
				fn_to(false);
			} else if (a < 20) {
				bk_half((int)(r >> 8 & 3u));
			} else if (a < 22) {
				cue_next(1);
			} else if (a < 24) {
				mix_in((int)(r >> 8 & 3u));
			} else if (a < 26) {
				key(ENG_FWD, true);
				step();
				tap((int)(r >> 8 & 3u));
				key(ENG_FWD, false);
			} else if (a < 28) {
				take_all(ENG_FWD);
			} else { /* the card's rate drops for a while */
				E.capacity = 300;
				run(wait * 8);
				E.capacity = 900;
			}
			run(wait);
		}
		for (int b = 0; b < 8000 && (E.roll || E.npend); b++) { /* a roll, a swap on its way: to its end */
			jstep();
		}
		for (int b = 0; b < 1250; b++) {
			jstep();
		}
		bool sw = false; /* a mix-in left open keeps its slot off the level: not at rest */

		for (int n = 0; n < 4; n++) {
			sw |= E.slot[n].vb >= 0;
		}
		if (!sw && !bk_one_level()) {
			first = first < 0 ? seed : first;
			bad++;
		}
		fn_to(false);
		bk_done();
	}
	CHECK(!bad);
	printf("  baked wash: %d runs of random level moves, speed steps, freezes, half speeds, mix-ins, swaps, takes, master records and rate drops: %d left the stems on two levels%s\n",
	       BK_SWEEP, bad, bad ? " (CHECK above)" : "");
	if (bad) {
		printf("    first seed %d\n", first);
	}
	bake_grp = 3;
}

/* Function + Play held: the transport stops. */
static void fn_stop(void)
{
	key(ENG_FN, true);
	step();
	key(ENG_PLAY, true);
	for (int b = 0; b < 700 && E.playing; b++) {
		step();
	}
	key(ENG_PLAY, false);
	step();
	key(ENG_FN, false);
	run(300);
}

/* A move that stands still on a refusal does not hold the busy rule, and the reset is never asked
 * it: the way to the room stays open.
 */
static void play_triple(void)
{
	for (int i = 0; i < 3; i++) {
		key(ENG_PLAY, true);
		run(4);
		key(ENG_PLAY, false);
		run(8);
	}
	run(300);
}

static void test_bake_stall(void)
{
	uint16_t xf;
	uint32_t n0;

	/* the first stem went, the second finds no room for its crossfade: the rest goes in place, no nack */
	bk_moving();
	xf = E.cfg.cost[ENG_CY_XFADE];
	E.cfg.cost[ENG_CY_XFADE] = 3000;
	n0 = E.nacks;
	run(100);
	CHECK(E.bk.cur == 2 && !E.bk.st && bk_one_level() && E.nacks == n0 && E.underruns == 0);
	/* the song speed a step up is taken (the move is over) */
	bk_tap(ENG_FWD);
	CHECK(E.nacks == n0 && E.spd_i == 1);
	E.cfg.cost[ENG_CY_XFADE] = xf;
	fn_to(false);
	bk_done();
	/* the reset inside a move, or after one that went in place: every slot back from half speed, no refusal */
	for (int pass = 0; pass < 2; pass++) {
		bk_moving();
		E.cfg.cost[ENG_CY_XFADE] = pass ? 3000 : xf;
		E.slot[3].half = true;
		fn_to(false);
		run(pass ? 600 : 0);
		n0 = E.nacks;
		CHECK(pass ? E.bk.cur == 2 && !E.bk.st : E.bk.st == 2 && (E.slot[1].vb >= 0 || E.slot[0].vb >= 0 || bk_at(1) == 0));
		play_triple();
		CHECK(!E.slot[3].half && E.nacks == n0);
		E.cfg.cost[ENG_CY_XFADE] = xf;
		run(1500);
		CHECK(E.bk.cur == 2 && bk_one_level());
		bk_done();
	}
}

/* The CPU guard inside a wash's level move (the owner's song: 4 lo-fi stems, other and vocals
 * washed, 4 levels, the device's cost table): the move is shed, not a stem. The level is asked
 * again by the fader's next move, however small, and by itself when the guard's hold (10 s) is
 * over. (It was refused until the fader had been at its bottom: a wash off its fader's level.)
 */
static void test_bake_guard(void)
{
	struct eng_cfg c;

	for (int at = 2; at < 4; at++) { /* the guard as the first, then as the second washed stem crossfades */
		eng_cfg_default(&c);
		c.half = true;
		c.pads = ENG_PAD_GRAIN;
		bake_grp = 12;
		lofi_half = true;
		bake_songs(4);
		setup_cfg(0, &c);
		faders(1023, 1023, 1023, 1023);
		play_from_start();
		run_to(60000);
		fn_to(true);
		bk_fader(1, 255);
		for (int b = 0; b < 2000 && !(E.slot[at].vb >= 0 && E.slot[at].x.v > 0.3f); b++) {
			step();
		}
		CHECK(E.bk.st == 2 && E.slot[at].vb >= 0);
		eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
		run(30);
		eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
		run(2);
		CHECK(E.cpu_fades == 1 && E.nacks == 1 && E.nk.why == ENG_NK_GUARD && !E.bk.ref && E.bk.want == 0);
		run(1500);
		CHECK(E.bk.cur == 0 && bk_one_level() && E.nacks == 1 && E.underruns == 0 && voices_used() == 4);
		for (int n = 0; n < ENG_SLOTS; n++) {
			const struct eng_slot *s = &E.slot[n];

			CHECK(s->va >= 0 && s->vb < 0 && !s->cut && !s->xdead && s->mute.v == 1.0f && s->vol.v == 1.0f && bk_at(n) == 0);
		}
		if (at == 2) { /* the wash again: a nudge of the fader inside its level */
			no_thaw();
			fader(1, 1015);
			run(1000);
		} else { /* ... or the hold's end */
			run(3000);
			CHECK(E.bk.cur == 0);
			run(1500);
		}
		CHECK(E.bk.cur == 4 && bk_one_level() && bk_at(2) == 4 && bk_at(3) == 4 && E.nacks == 1);
		fn_to(false);
		bk_done();
	}
	bake_grp = 3;
}

/* The owner's song: 4 lo-fi stems, other and vocals washed, 4 levels, the device's cost table. */
static void bk_owner(void)
{
	struct eng_cfg c;

	eng_cfg_default(&c);
	c.half = true;
	c.pads = ENG_PAD_GRAIN;
	bake_grp = 12;
	lofi_half = true;
	lofi_hiss = 1;
	bake_songs(4);
	lofi_hiss = 0;
	setup_cfg(0, &c);
	faders(1023, 1023, 1023, 1023);
	play_from_start();
	run_to(60000);
}

static int bk_model(void)
{
	return eng_fx_cycles(&E) + ENG_CPU_FRAME * 85 / 100 - eng_fx_budget(&E);
}

/* The lead song's place in its beat less the master grid's, in beats (-0.5 .. 0.5). */
static double beat_off(void)
{
	double m = ((double)E.M * 4294967296.0 - (double)E.g0_q) / (double)E.beat_q;
	double sb = (double)E.beat_q / 4294967296.0 * ((double)E.tl[0].inc_q / 4294967296.0);
	double s = ((double)E.tl[0].S + (double)E.tl[0].sfrac / 4294967296.0) / sb;
	double d = (s - floor(s)) - (m - floor(m));

	return d - floor(d + 0.5);
}

/* The guard's turn at the stems: two events inside 250 ms. */
static void guard_voices(void)
{
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(30);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
}

static void speed_taps(int k, int n)
{
	fn_to(true);
	for (int i = 0; i < n; i++) {
		bk_tap(k);
		run(400);
	}
	fn_to(false);
}

/* The guard takes the song speed a step back toward x 1 where it would cut a stem (the owner's
 * song, its 4 lo-fi stems resampling at x 1.5; at x 0.75 with the ring up on a wash).
 */
static void test_guard_speed(void)
{
	double off;

	bk_owner();
	speed_taps(ENG_FWD, 2);
	CHECK(E.spd_i == 2 && E.nacks == 0 && E.tl[0].inc_q == 3ull << 31);
	off = beat_off();
	guard_voices();
	CHECK(E.spd_i == 1 && E.nacks == 1 && E.nk.why == ENG_NK_GUARD && E.cpu_fades == 1 && !E.gcut && !E.bpm_steps);
	CHECK(E.tl[0].inc_q == (uint64_t)87381u << 16 && fabs(beat_off() - off) < 1e-4);
	run(700);
	CHECK(fabs(beat_off() - off) < 1e-4 && E.underruns == 0);
	speed_taps(ENG_FWD, 1); /* the hand's step up again: held for 5 s */
	CHECK(E.spd_i == 1 && E.nacks == 2 && E.nk.why == ENG_NK_CPU);
	guard_voices();
	CHECK(E.spd_i == 0 && E.nacks == 3 && E.cpu_fades == 2 && E.tl[0].inc_q == 1ull << 32 && fabs(beat_off() - off) < 1e-4);
	for (int n = 0; n < ENG_SLOTS; n++) {
		CHECK(E.slot[n].va >= 0 && !E.slot[n].cut && E.slot[n].mute.v == 1.0f);
	}
	run(2500);
	speed_taps(ENG_FWD, 1); /* the hold over: the hand's step is taken */
	CHECK(E.spd_i == 1 && E.nacks == 3 && E.underruns == 0);
	guard_voices();
	CHECK(E.spd_i == 0 && E.nacks == 4);
	guard_voices(); /* at x 1 with nothing else left: the last stem is cut, and comes back */
	CHECK(E.spd_i == 0 && E.slot[3].cut && E.gcut == 8 && E.nacks == 5);
	run(600);
	CHECK(!E.slot[3].cut && !E.gcut);
	bk_done();
	/* the wash and its ring up, then x 0.75: the ladder, the ring, then the speed; no stem */
	bk_owner();
	fn_to(true);
	bk_fader(3, 255);
	bk_fader(1, 255);
	run(1500);
	speed_taps(ENG_RWD, 1);
	CHECK(E.spd_i == -1 && E.bk.cur == 4 && E.gr.bon && !E.gr.bidle && E.nacks == 0);
	off = beat_off();
	for (int i = 0; i < 8 && E.spd_i; i++) {
		guard_voices();
	}
	CHECK(E.spd_i == 0 && !E.gr.bon && E.nacks == 2 && !E.gcut && E.bk.cur == 4 && fabs(beat_off() - off) < 1e-4);
	for (int n = 0; n < ENG_SLOTS; n++) {
		CHECK(E.slot[n].va >= 0 && !E.slot[n].cut && E.slot[n].mute.v == 1.0f);
	}
	run(700);
	CHECK(E.underruns == 0 && bk_one_level() && fabs(beat_off() - off) < 1e-4);
	bk_done();
	bake_grp = 3;
	/* x 1 in a 48 kHz mix, a slot at half speed (resampling): back to full speed, no stem cut */
	lofi_sh = 1;
	make_songs();
	lofi_sh = 0;
	setup(0, 65536);
	E.cfg.cost[ENG_CY_VOICE] = eng_cycles[ENG_CY_VOICE]; /* the device's table: a resampling voice costs more */
	E.cfg.cost[ENG_CY_RESAMPLE] = eng_cycles[ENG_CY_RESAMPLE];
	play_from_start();
	run(300);
	bk_half(2);
	CHECK(E.slot[2].half && E.nacks == 0);
	guard_voices();
	CHECK(!E.slot[2].half && E.nacks == 1 && E.nk.why == ENG_NK_GUARD && E.cpu_fades == 1 && !E.gcut);
	run(300);
	CHECK(E.underruns == 0);
	guard_voices(); /* (nothing left: the cut) */
	CHECK(E.gcut == 8);
	make_songs();
}

/* The way down to dry is never refused and never sticks (the owner's song, the three ways the
 * wash was found stuck on its top level): no room for a crossfade after the ring's whole ladder,
 * and the washed stems come down in place. The largest step between two samples of the output
 * over the way down, against the largest in the same passage with no move: the wash left up, and
 * the song dry all along (the 2 s before the move are other music: by where in the song the move
 * falls they were 0.7 to 1.5 times it, with no click in it).
 */
static int16_t dn_last[2];

static int dn_step(int blocks)
{
	int worst = 0;

	for (int b = 0; b < blocks; b++) {
		step();
		for (int i = 0; i < ENG_BLOCK * 2; i++) {
			int d = out[i] - (i < 2 ? dn_last[i] : out[i - 2]);

			worst = (d < 0 ? -d : d) > worst ? (d < 0 ? -d : d) : worst;
		}
		dn_last[0] = out[ENG_BLOCK * 2 - 2];
		dn_last[1] = out[ENG_BLOCK * 2 - 1];
	}
	return worst;
}

/* The song to 2 s before the move, Function down: the wash at the top (or never raised), the layer's devices and the speed of `way`. */
static void dn_setup(int way, bool wash)
{
	bk_owner();
	if (way == 0) {
		speed_taps(ENG_RWD, 1);
	} else if (way == 2) {
		bk_half(0);
	}
	fn_to(true);
	if (wash) {
		bk_fader(1, 255);
	} else {
		run(16);
	}
	run(1500);
	if (way != 3) {
		bk_fader(3, 255);
		run(100);
	}
	if (way != 1) {
		bk_fader(0, 255);
		bk_fader(2, 255);
	}
	fn_to(false);
	if (way == 1 || way == 3) {
		speed_taps(ENG_FWD, 2);
	}
	run(700);
	CHECK(E.bk.cur == (wash ? 4 : 0) && !E.bk.st && E.spd_i == (way == 0 ? -1 : way == 2 ? 0 : 2));
	(void)dn_step(1000);
	fn_to(true);
}

static void test_bake_down(void)
{
	for (int way = 0; way < 4; way++) {
		uint32_t n0;
		int same, up, over, gone = 0, model, len = 8;

		dn_setup(way, true);
		model = bk_model();
		n0 = E.nacks;
		fader(1, 0);
		over = dn_step(8); /* (the fader at its bottom is taken 7 blocks on) */
		for (int b = 0; b < 1500 && (E.bk.cur || E.bk.st); b++, len++) {
			int d = dn_step(1);

			over = d > over ? d : over;
			gone += E.bk.dip != 0;
		}
		CHECK(E.bk.cur == 0 && !E.bk.st && !E.bk.dip && bk_one_level() && E.nacks == n0 && E.underruns == 0);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(E.slot[n].va >= 0 && !E.slot[n].cut && E.slot[n].mute.tgt == 1.0f && bk_at(n) == 0);
		}
		fn_to(false);
		bk_done();
		dn_setup(way, false); /* the same blocks of the song dry, and with the wash left up */
		same = dn_step(len);
		fn_to(false);
		bk_done();
		dn_setup(way, true);
		up = dn_step(len);
		same = up > same ? up : same;
		/* with the ring up its last step makes the crossfade's room; with none: in place */
		CHECK((way == 3 ? gone > 0 : way == 0 || gone == 0) && gone < 40 && len < 1500 && over <= same + same / 4);
		printf("  the wash down with no room (%s; the model %d of %d before): dry, %s (%d ms), the largest sample step %d (%d in the same blocks with no move), no refusal\n",
		       way == 0 ? "x 0.75, space + color + ring" : way == 1 ? "the ring, then x 1.5" :
		       way == 2 ? "slot 1 at half speed, space + color + ring" : "space + color, then x 1.5",
		       model, ENG_CPU_FRAME * 85 / 100, gone ? "in place, the washed stems cut" : "by crossfades, the ring off for them", 2 * gone, over, same);
		fn_to(false);
		bk_done();
	}
	/* the wash is not refused for the ring: where the stems on a level would not fit with the ring
	 * they start (space up at x 1.5) the ring goes out for them, no nack, and is back by itself
	 * when there is room: the speed back to x 1
	 */
	bk_owner();
	speed_taps(ENG_FWD, 2);
	fn_to(true);
	bk_fader(3, 255);
	bk_fader(0, 255);
	run(300);
	uint32_t n0 = E.nacks;

	bk_fader(1, 255);
	run(1500);
	fn_to(false);
	CHECK(E.bk.cur == 4 && !E.bk.rty && E.nacks == n0 && bk_one_level() && E.gr.lad == 4 &&
	      bk_model() <= ENG_CPU_FRAME * 85 / 100);
	speed_taps(ENG_RWD, 2);
	run(1500);
	CHECK(E.spd_i == 0 && E.bk.cur == 4 && bk_one_level() && E.gr.lad == 0 && E.nacks == n0 && E.underruns == 0);
	bk_done();
	bake_grp = 3;
}

/* A tempo step that lands over the cap all the same (no gesture is known to get there: the
 * state is made by raising a cost in the step's wait, the owner's song with the ring and the wash
 * up, a tap down): the ring goes down its ladder at the landing, no flash, and the model holds;
 * over by more than the whole ladder gives, the guard's order acts at once: its first thing, a
 * rung of the ladder (the guard itself goes on from what it measures).
 */
static int land_run(int more, int *lad, uint32_t *fades)
{
	bk_owner();
	fn_to(true);
	bk_fader(3, 255);
	run(600);
	bk_fader(1, 255);
	run(1500);
	for (int b = 0; b < 400 && (((int64_t)E.M << 32) - E.g0_q) % (int64_t)E.beat_q > (int64_t)ENG_BLOCK << 32; b++) {
		step();
	}
	bk_tap(ENG_RWD);
	CHECK(E.bpm_steps && E.gr.lad == 0 && E.nacks == 0);
	E.cfg.cost[ENG_CY_LIMIT] = (uint16_t)(E.cfg.cost[ENG_CY_LIMIT] + more);
	for (int b = 0; b < 400 && E.bpm_steps; b++) {
		step();
	}
	int at = bk_model();

	CHECK(!E.bpm_steps && E.spd_i == -1);
	*lad = E.gr.lad;
	*fades = E.cpu_fades + E.nacks;
	E.cfg.cost[ENG_CY_LIMIT] = (uint16_t)(E.cfg.cost[ENG_CY_LIMIT] - more);
	fn_to(false);
	bk_done();
	return at;
}

static void test_bake_land(void)
{
	int lad, cap = ENG_CPU_FRAME * 85 / 100;
	uint32_t fades;
	int m0 = land_run(0, &lad, &fades);

	CHECK(m0 <= cap && lad == 0 && fades == 0);
	int m1 = land_run(cap - m0 + 20, &lad, &fades); /* 20 over at the landing: a rung or two */

	CHECK(lad > 0 && fades == 0 && m1 <= cap);
	m1 = land_run(cap - m0 + 400, &lad, &fades); /* more than the whole ring */
	CHECK(lad == 1 && fades == 0 && m1 > cap);
	bake_grp = 3;
}

/* Two wash moves in a row with the ring up (the owner's song, x 0.75; the fader to a level and
 * 300 or 400 ms later to another, by way of the dry stems too, where the ring rests): the ring
 * is out for both and comes back once, after the second; it was out, back in one jump when the
 * first was done, and out again 100 ms later. Back a rung at a time, on a move to the dry stems
 * too.
 */
static void test_bake_ring_pair(void)
{
	static const uint8_t pair[][3] = {{2, 0, 4}, {4, 0, 4}, {1, 3, 1}, {0, 2, 4}, {4, 2, 0}};

	for (unsigned k = 0; k < 2 * sizeof(pair) / 3; k++) {
		const uint8_t *q = pair[k / 2];
		int outs = 0, jumps = 0;

		bk_owner();
		speed_taps(ENG_RWD, 1);
		fn_to(true);
		bk_fader(3, 255);
		run(600);
		bk_fader(1, q[0] * 255 / 4);
		run(1500);
		CHECK(E.bk.cur == q[0] && E.gr.lad == 0 && E.gr.bon);
		for (int b = 0; b < 2000; b++) {
			int was = E.gr.lad;

			if (b == 0 || b == (k & 1 ? 200 : 150)) {
				fader(1, q[b ? 2 : 1] * 1023 / 4);
			}
			step();
			outs += E.gr.lad > was && was < 4 && E.gr.lad == 4;
			jumps += E.gr.lad < was - 1;
		}
		CHECK(outs == 1 && jumps == 0 && E.gr.lad == 0 && E.gr.bon && E.bk.cur == q[2] && E.nacks == 0);
		fn_to(false);
		bk_done();
	}
	bake_grp = 3;
}

/* The guard's step holds its 10 s over a wash move (the owner's song at x 0.75, the ring and
 * the wash up, the guard twice: rung 2; a second later the wash to level 2, the ring out for its
 * crossfades): the ring comes back to the guard's rung and no further until the 10 s are over.
 * (It was full again 0.5 s after the move.)
 */
static void test_bake_guard_hold(void)
{
	int deep = 0, above = 0;

	bk_owner();
	speed_taps(ENG_RWD, 1);
	fn_to(true);
	bk_fader(3, 255);
	run(600);
	bk_fader(1, 255);
	run(1500);
	for (int i = 0; i < 2; i++) {
		eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
		run(30);
	}
	CHECK(E.gr.lad == 2 && E.nacks == 0 && E.gr.bon);
	run(440);
	fader(1, 512);
	for (int b = 0; b < 4400; b++) { /* (to 9.8 s after the guard's second step) */
		step();
		deep = E.gr.lad > deep ? E.gr.lad : deep;
		above += E.gr.lad < 2;
	}
	CHECK(deep == 4 && above == 0 && E.gr.lad == 2 && E.bk.cur == 2 && bk_one_level() && E.nacks == 0);
	run(300);
	CHECK(E.gr.lad == 0 && E.gr.bon);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* The guard while the ring is out for a wash move (the owner's song at x 0.75, the ring and the
 * wash up, the wash to level 2: the ladder's last rung for the crossfades): the ring is not what
 * it takes, a bank with no band frees nothing; no flash, and the ring is back after the move.
 * (It took the bank off with the double flash.)
 */
static void test_bake_guard_out(void)
{
	bk_owner();
	speed_taps(ENG_RWD, 1);
	fn_to(true);
	bk_fader(3, 255);
	run(600);
	bk_fader(1, 255);
	run(1500);
	fader(1, 512);
	for (int b = 0; b < 200 && E.gr.lad < 4; b++) {
		step();
	}
	CHECK(E.gr.lad == 4 && E.gr.bon);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(E.gr.bon && !E.gr.bref && E.nacks == 0 && E.cpu_fades == 0);
	run(2000);
	CHECK(E.gr.bon && E.gr.lad == 0 && E.bk.cur == 2 && bk_one_level() && E.nacks == 0);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* The ring on and out (the owner's song a step down, ring, space, color and the wash up) and
 * a CPU guard event: what the guard takes is not room for the ring. The ring stays on its
 * rung for the guard's hold, a second event finds no ring to take, and the ring is back by
 * itself after the hold. (It climbed into the room at once: the model higher than before the
 * event, and the next one took the bank off with the flash.)
 */
static void test_bake_guard_room(void)
{
	bk_owner();
	speed_taps(ENG_RWD, 1);
	fn_to(true);
	bk_fader(3, 255);
	run(300);
	bk_fader(0, 255);
	run(300);
	bk_fader(2, 255);
	run(300);
	bk_fader(1, 255);
	run(2000);
	CHECK(E.bk.cur == 4 && E.gr.bon && E.gr.lad == 4 && E.gr.von && E.gr.con);
	int m0 = bk_model();

	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(E.cpu_fades == 1 && E.gr.von + E.gr.con == 1);
	for (int b = 0; b < 60; b++) {
		step();
		CHECK(E.gr.lad == 4 && bk_model() <= m0); /* (what it took fades for some blocks) */
	}
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(E.cpu_fades == 2 && E.gr.bon && !E.gr.bref && !E.gr.von && !E.gr.con);
	run(4800);
	CHECK(E.gr.bon && E.gr.lad == 4);
	run(600);
	CHECK(E.gr.bon && E.gr.lad < 4 && bk_model() <= ENG_CPU_FRAME * 85 / 100);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* The guard's hold outlives the hand: the guard took a rung of the ring (the model said it
 * fit), the ring's fader goes down and up inside the 10 s: the ring is back on the guard's rung,
 * not above, and at its full rung by itself when the hold is over. (The bank going off dropped
 * the hold: the ring came back full at once.)
 */
static void test_bake_guard_hand(void)
{
	bk_owner();
	fn_to(true);
	bk_fader(3, 255);
	run(300);
	bk_fader(1, 255);
	run(2000);
	CHECK(E.bk.cur == 4 && E.gr.bon && E.gr.lad == 0);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(100);
	CHECK(E.gr.lad == 1 && E.cpu_fades == 0 && E.nacks == 0);
	no_thaw();
	fader(3, 0);
	run(150);
	CHECK(!E.gr.bon);
	fader(3, 1023);
	run(1500);
	CHECK(E.gr.bon && E.gr.lad == 1 && E.nacks == 0);
	run(3100);
	CHECK(E.gr.bon && E.gr.lad == 1);
	run(400);
	CHECK(E.gr.bon && E.gr.lad == 0 && bk_model() <= ENG_CPU_FRAME * 85 / 100);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* The ring's fader taken down and up while the ring is out for the wash (the owner's song at
 * x 0.75; ring, space, color, then the wash: no room for the ring beside it, so it is out, no
 * flash): asked again it is on and out as before, said with one flash, and comes back by itself
 * when there is room (the song back at x 1). (It was refused, the bank off until the fader had
 * been down and up once more with room.)
 */
static void test_bake_ring_again(void)
{
	bk_owner();
	speed_taps(ENG_RWD, 1);
	fn_to(true);
	bk_fader(3, 255);
	run(300);
	bk_fader(0, 255);
	run(300);
	bk_fader(2, 255);
	run(300);
	bk_fader(1, 255);
	run(2000);
	CHECK(E.bk.cur == 4 && E.gr.bon && E.gr.lad == 4 && E.nacks == 0);
	fader(3, 0);
	run(100);
	CHECK(!E.gr.bon);
	fader(3, 1023);
	run(500);
	CHECK(E.gr.bon && !E.gr.bref && E.gr.lad == 4 && E.nacks == 1 && E.nk.why == ENG_NK_CPU);
	fn_to(false);
	speed_taps(ENG_FWD, 1);
	run(1000);
	CHECK(E.spd_i == 0 && E.gr.bon && E.gr.lad == 0 && E.nacks == 1 && bk_model() <= ENG_CPU_FRAME * 85 / 100);
	bk_done();
	bake_grp = 3;
}

/* A device asked while a wash move goes in place (its stems cut for some blocks): counted with
 * the stems where they land, so the model is never over the cap, in the move or after it. (The
 * cut stems counted as cut: the space got in on a model the landing went over, for good.)
 */
static void test_bake_dip_ask(void)
{
	int dips = 0, at = 0;

	for (int d = -11; d < 10; d++) { /* (the first pass finds the block the move goes in place) */
		int over = 0, ask = at ? at + d : -1;

		bk_owner();
		speed_taps(ENG_RWD, 1);
		fn_to(true);
		bk_fader(3, 255);
		run(300);
		bk_fader(2, 255);
		run(300);
		bk_fader(1, 255);
		run(2000);
		no_thaw();
		fader(1, 500); /* the wash 4 > 2: no room for a crossfade, in place */
		for (int b = 0; b < 1500; b++) {
			if (b == ask - 4) {
				fader(0, 0); /* (taken at the bottom) */
			} else if (b == ask) {
				dips += E.bk.dip != 0;
				fader(0, 1023);
			}
			step();
			at = !at && E.bk.dip ? b : at;
			over += bk_model() > ENG_CPU_FRAME * 85 / 100;
		}
		CHECK(E.bk.cur == 2 && !E.bk.st && over == 0);
		fn_to(false);
		bk_done();
		bake_grp = 3;
	}
	CHECK(dips > 0);
}

/* The ring's fader down and up with the ring down its ladder ends as it began: on, at the rung
 * that fits, no flash. (At a rung between the first and the last the ask found the room a band
 * fade away and was refused: the bank off for good, with the flash.) Swept over the room left.
 */
static void test_bake_ring_rung(void)
{
	int rungs = 0;

	for (int more = 0; more < 180; more += 6) {
		bk_owner();
		speed_taps(ENG_RWD, 1);
		E.cfg.cost[ENG_CY_LIMIT] += (uint16_t)more;
		fn_to(true);
		bk_fader(3, 255);
		run(300);
		bk_fader(1, 255);
		run(3000);
		int lad = E.gr.lad; /* (4: on and out, said with the flash at each ask) */
		uint32_t n0 = E.nacks;

		rungs |= 1 << lad;
		CHECK(E.bk.cur == 4 && E.gr.bon);
		no_thaw();
		fader(3, 0);
		run(150);
		CHECK(!E.gr.bon);
		fader(3, 1023);
		run(1500);
		CHECK(E.gr.bon && E.gr.lad == lad && E.nacks == n0 + (lad == 4) && bk_model() <= ENG_CPU_FRAME * 85 / 100);
		fn_to(false);
		bk_done();
	}
	CHECK(rungs == 31); /* (the sweep has every rung) */
	bake_grp = 3;
}

/* Song 0 of bake_songs(nb) with all of it again at the song speed's steps `bits` names: each
 * step's stems, then its wash tracks, every one its x 1 track decoded and put through the
 * player's Hermite at the step's ratio, as the packers make them; the pad, the table's blocks
 * (not read by the player).
 */
static uint32_t spd_put(uint32_t src, uint32_t stored, uint32_t q, uint32_t at, uint32_t nb)
{
	static int16_t x[(SBLK + 1) * ENG_FPB * 2], pcm[ENG_FPB * 2];
	uint8_t idx[2] = {0, 0};

	memset(x, 0, sizeof(x));
	for (uint32_t b = 0; b * ENG_FPB < stored; b++) {
		(void)adpcm_decode(img + 512 * (size_t)(src + b), x + 2 * ENG_FPB * b);
	}
	for (uint32_t j = 0; j < nb * ENG_FPB; j++) {
		uint64_t p = (uint64_t)j * q;
		int64_t i = (int64_t)(p >> 16), n = stored;
		float u = (float)(p & 0xFFFF) / 65536.0f;

		for (int c = 0; c < 2; c++) {
			float x0 = x[2 * (i ? i - 1 : 0) + c], x1 = i < n ? x[2 * i + c] : 0.0f;
			float x2 = i + 1 < n ? x[2 * i + 2 + c] : 0.0f, x3 = i + 2 < n ? x[2 * i + 4 + c] : 0.0f;
			float cc = 0.5f * (x2 - x0), v = x1 - x2, w = cc + v, a = w + v + 0.5f * (x3 - x1);
			float y = ((a * u - (w + a)) * u + cc) * u + x1;

			pcm[2 * (j % ENG_FPB) + c] = (int16_t)(y > 32767.0f ? 32767 : y < -32768.0f ? -32768 : lrintf(y));
		}
		if (j % ENG_FPB == ENG_FPB - 1) {
			adpcm_encode(pcm, img + 512 * (size_t)(at + j / ENG_FPB), idx);
		}
	}
	return nb;
}

static void spd_bake_song(uint8_t bits, int nb)
{
	struct eng_song s;
	uint32_t nt = (uint32_t)(nb * __builtin_popcount((unsigned)bake_grp)), at, first, tracks = nt;

	bake_songs(nb);
	CHECK(eng_song_parse(img, LBA0, items[0].blocks, &s) == 0 && s.nbake == nb);
	first = at = 1 + ((uint32_t)bake_stems + nt) * BK_H;
	for (int k = 0; k < 6; k++) {
		uint32_t q = eng_spd_q16[eng_spd_step[k] + 3], stored = (s.frames + 1) >> 1;

		for (uint32_t n = 0; bits >> k & 1u && n < (uint32_t)bake_stems + nt; n++) { /* the stems it has, then the wash's tracks */
			bool stem = n < (uint32_t)bake_stems;

			at += spd_put(1 + n * BK_H, stored, q, at, stem ? eng_spd_blocks(&s, (int)n, eng_spd_step[k]) : eng_spd_wblocks(&s, eng_spd_step[k]));
			tracks++;
		}
	}
	uint32_t tb = 1 + (tracks > 28 ? (tracks - 28 + 30) / 31 : 0);

	at += nt > 1 && (at - first + tb - 1) % nt == 0;
	memset(img + 512 * (size_t)at, 0, 512 * (size_t)tb);
	img[199] = bits;
	le32(img + 508, eng_crc32(img, 508));
	items[0].blocks = at + tb;
	CHECK(eng_song_parse(img, LBA0, items[0].blocks, &s) == 0 && s.spd == bits && s.nbake == nb);
}

/* The wash at a baked speed is the wash at x 1: its tracks are baked for the step too. Raised on
 * a baked step the washed stems go to the step's wash tracks (it read the x 1 tracks against the
 * step's timeline); the step back takes them to the x 1 tracks with the stems; a wash asked
 * between a speed's tap and its beat lands on the step's tracks, never over the cap; the freeze
 * loops on the step's track and comes back. The model's cycles are those of x 1.
 */
static uint32_t spd_wlba(int slot, int lv, int step)
{
	const struct eng_song *g = &E.tl[0].song;
	uint32_t nb;

	return step ? eng_spd_track(g, slot, lv, step, &nb) : g->bake + (uint32_t)(slot * g->nbake + lv - 1) * g->blen;
}

static bool spd_wash_at(int lv, int step)
{
	return E.tl[0].bstep == step && bk_all(lv) && E.voice[E.slot[0].va].lba == spd_wlba(0, lv, step) &&
	       E.voice[E.slot[1].va].lba == spd_wlba(1, lv, step);
}

/* The same with lo-fi stems and a wash: songs of 1, 2 and 3 stems, mixed at 48 and at 24 kHz, the
 * wash down and up (the step's wash tracks then).
 */
static void test_speed_baked_lands_wash(void)
{
	for (int k = 0; k < 12; k++) {
		bool up = k & 1;

		bake_stems = 1 + k / 4;
		bake_grp = bake_stems > 1 ? 3 : 1;
		lofi_half = k >> 1 & 1;
		spd_bake_song(0x04, 3);
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		E.cfg.fn_brake = false;
		play_from_start();
		run_to(60000);
		if (up) {
			fn_to(true);
			bk_fader(1, 170);
			run(900);
			fn_to(false);
			CHECK(E.bk.cur == 2 && E.voice[E.slot[0].va].bk == 2);
		}
		int at = spd_lands(false);

		run(600);
		CHECK(at >= 0 && at < 760 && !E.spd_dip && E.underruns == 0 && E.nacks == 0 && eng_hs(&E) == (int)lofi_half);
		CHECK(E.voice[E.slot[0].va].lba == spd_wlba(0, up ? 2 : 0, -1) && !E.voice[E.slot[0].va].under);
		CHECK(E.tl[0].song.stem[bake_stems].blocks == 0 && E.slot[3].mute.tgt == 1.0f);
	}
	bake_stems = 4;
	bake_grp = 3;
	lofi_half = false;
	make_songs();
}

/* A held freeze is a sustained sound: its stems loop there and back over 12 blocks with no hole,
 * however slow the card. The loop's blocks are the frozen voice's path and stay in its cache for
 * as long as the freeze is held (its path went straight on past the loop's end, the blocks behind
 * fell out of the cache, and with a read every 4 blocks the voice was silent about 10 ms where
 * the loop turned around).
 */
static void test_bake_freeze_hold(void)
{
	for (int lat = 0; lat < 8; lat += lat ? 4 : 3) {
		int quiet = 0, turns = 0;
		int8_t dir = 1;

		lofi_half = true;
		spd_bake_song(0x04, 3);
		setup(lat, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		play_from_start();
		run_to(60000);
		fn_to(true);
		bk_fader(1, 170);
		run(900);
		CHECK(E.bk.cur == 2 && bk_one_level() && E.nacks == 0);
		key(ENG_FWD, true);
		run(260);
		CHECK(E.bk.frz && bk_at(0) == -1 && bk_at(1) == -1);
		for (int b = 0; b < 1500; b++) {
			step();
			for (int n = 0; n < 2; n++) {
				const struct eng_voice *v = &E.voice[E.slot[n].va];

				quiet += v->under || v->uf < 1.0f;
			}
			turns += E.voice[E.slot[0].va].dir != dir;
			dir = E.voice[E.slot[0].va].dir;
		}
		CHECK(E.bk.frz && turns >= 10 && quiet == 0 && E.nacks == 0 && E.underruns == 0);
		key(ENG_FWD, false);
		run(1250);
		CHECK(!E.bk.frz && bk_one_level() && E.bk.cur == 2 && E.nacks == 0);
		fn_to(false);
		bk_done();
	}
	lofi_half = false;
	make_songs();
}

/* A speed step while the freeze is held does not touch the frozen stems: they stay on the loop
 * they hold, on the track it was made on, and take the step's tracks when the freeze lets go
 * (the step took them to the new track in place: cut 24 ms, 228 ms with a read every 8 blocks).
 */
static void test_bake_speed_freeze(void)
{
	int quiet = 0;
	uint32_t lba[3];

	lofi_half = true;
	spd_bake_song(0x04, 3);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	play_from_start();
	run_to(60000);
	fn_to(true);
	bk_fader(1, 170);
	run(900);
	CHECK(spd_wash_at(2, 0) && E.nacks == 0);
	key(ENG_FWD, true);
	run(260);
	CHECK(E.bk.frz);
	lba[0] = E.voice[E.slot[0].va].lba;
	lba[1] = E.voice[E.slot[1].va].lba;
	lba[2] = E.voice[E.slot[2].va].lba;
	key(ENG_RWD, true);
	for (int b = 0; b < 700; b++) {
		step();
		if (b == 3) {
			key(ENG_RWD, false);
		}
		for (int n = 0; n < 2; n++) {
			const struct eng_voice *v = &E.voice[E.slot[n].va];

			quiet += v->under || v->uf < 1.0f || E.slot[n].mute.v < 1.0f || E.spd_dip;
		}
	}
	CHECK(E.tl[0].bstep == -1 && E.bk.frz && quiet == 0 && E.nacks == 0 && E.underruns == 0);
	CHECK(E.voice[E.slot[0].va].lba == lba[0] && E.voice[E.slot[1].va].lba == lba[1]);
	CHECK(E.voice[E.slot[2].va].lba != lba[2]); /* (a stem not in the wash: on the step's track) */
	key(ENG_FWD, false);
	run(1250);
	CHECK(!E.bk.frz && spd_wash_at(2, -1) && E.nacks == 0 && E.underruns == 0);
	fn_to(false);
	bk_done();
	lofi_half = false;
	make_songs();
}

/* A speed step tapped just before a brake: the brake wins. Its stems are off the timeline for
 * the brake and the tape start, so none can be read ahead; the step waits and lands on a beat
 * after the tape start, read ahead as ever (it landed in the brake and cut all four slots).
 */
static void test_speed_baked_brake(void)
{
	int cut = 0, in_tape = 0, was = 0;

	spd_song(0x08);
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	play_from_start();
	run(700);
	for (int i = 0; i < 2000; i++) { /* to 200 blocks before a beat: the brake (rwd held 250 ms) is on by then */
		int64_t ph = (((int64_t)E.M << 32) - E.g0_q) % (int64_t)E.beat_q;

		if ((((int64_t)E.beat_q - (ph < 0 ? ph + (int64_t)E.beat_q : ph)) >> 32) / ENG_BLOCK == 200) {
			break;
		}
		step();
	}
	key(ENG_FN, true);
	run(5);
	tap(ENG_FWD);
	run(20);
	CHECK(E.tl[0].bstep == 0 && E.spd_i == 1);
	key(ENG_RWD, true); /* the brake, held 2 beats */
	for (int b = 0; b < 1500; b++) {
		step();
		if (b == 600) {
			key(ENG_RWD, false);
			key(ENG_FN, false);
		}
		cut += E.spd_dip != 0;
		in_tape += E.tl[0].bstep != was && E.tape != 0;
		was = E.tl[0].bstep;
	}
	CHECK(E.tl[0].bstep == 1 && E.spd_i == 1 && cut == 0 && in_tape == 0 && E.tape == 0);
	CHECK(E.underruns == 0 && E.nacks == 0);
	make_songs();
}

/* A step tapped inside a brake (fwd, with rwd held) or in the tape start after its let-go is a
 * step like one tapped before it: taken, and landing on a beat after the tape start (it was
 * dropped with nothing shown until 400 ms after the let-go). On a song with the step's tracks and
 * on one without (resampled).
 */
static void test_speed_in_brake(void)
{
	static const int16_t at[] = {100, 300, 400, 450, 500, 550, 590, 610, 650, 700}; /* (let go at 600) */

	for (unsigned k = 0; k < 2 * sizeof(at) / sizeof(at[0]); k++) {
		bool baked = k & 1;
		int tap_at = at[k / 2], cut = 0, in_tape = 0, was = 0, braked = 0;

		spd_song(baked ? 0x08 : 0);
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		play_from_start();
		run(900);
		key(ENG_FN, true);
		run(5);
		key(ENG_RWD, true); /* the brake, held 1.2 s */
		for (int b = 0; b < 2000; b++) {
			step();
			if (b == 600) {
				key(ENG_RWD, false);
			}
			if (b == tap_at || b == tap_at + 6) {
				key(ENG_FWD, b == tap_at);
			}
			braked += b == 400 && E.tape != 0;
			cut += E.spd_dip != 0;
			in_tape += E.tl[0].bstep != was && E.tape != 0;
			was = E.tl[0].bstep;
		}
		key(ENG_FN, false);
		run(50);
		CHECK(braked && E.spd_i == 1 && E.tl[0].bstep == (int)baked && !E.bpm_steps && E.tape == 0);
		CHECK(cut == 0 && in_tape == 0 && E.underruns == 0 && E.nacks == 0);
	}
	make_songs();
}

/* The stop gesture (Function + Play, or the vol pair where it decodes) held ms. */
static void stop_hold(bool pair, int ms)
{
	key(pair ? ENG_VDN : ENG_FN, true);
	key(pair ? ENG_VUP : ENG_PLAY, true);
	run(ENG_MS(ms));
	key(pair ? ENG_VUP : ENG_PLAY, false);
	key(pair ? ENG_VDN : ENG_FN, false);
	run(10);
}

/* master frames from the last bar line to M */
static int64_t into_bar(void)
{
	int64_t bar = (int64_t)(E.beat_q * E.bpb), x = ((int64_t)((uint64_t)E.M << 32) - E.g0_q + E.g0_k * (int64_t)E.beat_q) % bar;

	return (x < 0 ? x + bar : x) >> 32;
}

/* Stopped, the stop gesture again: back to the start of the bar the song stopped in (the song
 * and the clock by the same stretch, the voices there); again from a bar's start: the song's
 * start, Play then as the first time. By Function + Play and by the vol pair where it decodes.
 * Held on 4.5 s it does not power off; a tap stays a tap (the jam's arm); a latched loop is let
 * go; the wash comes back on the level it had, no underrun.
 */
static void test_stop_back(void)
{
	for (int c = 0; c < 2; c++) {
		setup(1, 65536);
		E.cfg.pair = c;
		run(10);
		tap(ENG_PLAY);
		run(1700);
		if (c) {
			tap(ENG_PLAY); /* a Play loop, latched */
			run(700);
			CHECK(E.loop_on);
		}
		stop_hold(c, 1020);
		int64_t m0 = E.M, s0 = E.tl[0].S, in = into_bar();

		CHECK(!E.playing && in > 0);
		stop_hold(c, 900); /* let go before 1 s: nothing */
		CHECK(E.M == m0 && E.tl[0].S == s0 && E.jam.mode == ENG_JAM_IDLE);
		stop_hold(c, c ? 1020 : 4500);
		CHECK(!E.playing && E.started && !E.loop_on && m0 - E.M == in && into_bar() == 0 && P.offs == 0);
		CHECK(llabs(s0 - E.tl[0].S - in) <= 1 && E.jam.mode == ENG_JAM_IDLE && E.nacks == 0);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(E.voice[E.slot[n].va].ipos == E.tl[0].S);
		}
		tap(ENG_PLAY);
		run(300);
		CHECK(E.playing && E.underruns == 0);
		stop_hold(c, 1020);
		stop_hold(c, 1020);
		CHECK(!E.playing && E.started && into_bar() == 0 && E.tl[0].S > 0);
		stop_hold(c, 1020); /* from a bar's start: the song's start */
		CHECK(!E.playing && !E.started && E.tl[0].S == 0);
		stop_hold(c, 1020); /* there already: nothing */
		CHECK(!E.started && E.tl[0].S == 0);
		tap(ENG_PLAY);
		run(300);
		CHECK(E.playing && E.started && E.M <= 304 * ENG_BLOCK && E.underruns == 0 && E.nacks == 0); /* (the clock from 0 again) */
	}
	/* a jam armed while stopped records from the tap on: the way back is in its log (the gesture's
	 * keys), the take goes on, and Play starts from the place gone back to
	 */
	setup(1, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	run(10);
	tap(ENG_PLAY);
	run(1700);
	stop_hold(false, 1020);
	fn_play_tap();
	run(5);
	CHECK(E.jam.mode == ENG_JAM_REC && !E.playing);
	uint32_t logged = E.jam.at;

	stop_hold(false, 1020);
	int64_t bar = E.tl[0].S;

	CHECK(E.jam.mode == ENG_JAM_REC && !E.playing && into_bar() == 0 && E.jam.at > logged && !E.jam.lost);
	tap(ENG_PLAY);
	run(100);
	CHECK(E.jam.mode == ENG_JAM_REC && E.playing && E.tl[0].S - bar <= 104 * ENG_BLOCK && E.underruns == 0 && E.nacks == 0);
	bk_owner();
	fn_to(true);
	bk_fader(1, 255);
	run(900);
	fn_to(false);
	CHECK(E.bk.cur == 4);
	stop_hold(false, 1020);
	stop_hold(false, 1020);
	CHECK(!E.playing && into_bar() == 0);
	tap(ENG_PLAY);
	run(600);
	CHECK(E.playing && E.bk.cur == 4 && !E.bk.st && bk_one_level() && E.underruns == 0 && E.nacks == 0);
	bake_grp = 3;
	bk_done();
	printf("  stopped, the stop gesture again: the start of the bar, then the song's start\n");
}

/* A step toward x 1 is never refused in a ride with no room: at x 1.5 with space and color (and
 * the ring) the wash ridden at 1 Hz, two steps down tapped at 6 places in the ride. Both are
 * taken each time (the steps refused there in a tester's run were the two after them, from x 1
 * on down: away from x 1, a resampled speed that does not fit beside a crossfade).
 */
static void test_speed_home_in_ride(void)
{
	for (int k = 0; k < 12; k++) {
		bk_owner();
		speed_taps(ENG_FWD, 2);
		fn_to(true);
		bk_fader(0, 255);
		bk_fader(2, 255);
		if (k & 1) {
			bk_fader(3, 255);
		}
		run(300);
		uint32_t n0 = E.nacks;

		for (int b = 0; b < 2400; b++) {
			int ph = b % 500, at = b - 700 - 37 * (k / 2);

			fader(1, (ph < 250 ? ph : 500 - ph) * 1023 / 250);
			if (at == 0 || at == 3 || at == 800 || at == 803) {
				key(ENG_RWD, at % 800 == 0);
			}
			step();
		}
		CHECK(E.spd_i == 0 && !E.bpm_steps && E.nacks == n0 && E.underruns == 0);
		fn_to(false);
	}
	bake_grp = 3;
	bk_done();
}

/* The reset (Play tapped three times) brings the song speed back to x 1 with the rest of it, on
 * one beat: the loop off, a reversed and a half-speed slot back on the timeline, the songs on
 * their x 1 tracks. From a resampled step and from a baked one (two steps down), a read every
 * block and every 4. No refusal, no underrun; on the baked song no slot is cut and no voice
 * silent (the slots' places on the timeline are read ahead on the x 1 tracks).
 */
static void test_reset_speed(void)
{
	for (int k = 0; k < 4; k++) {
		bool baked = k & 1;
		int at[4] = {-1, -1, -1, -1}, quiet = 0;

		spd_song(baked ? 0x06 : 0);
		setup(k & 2 ? 3 : 0, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.fn_brake = false;
		play_from_start();
		run(600);
		key(ENG_FN, true);
		run(5);
		tap(ENG_RWD);
		run(400);
		tap(ENG_RWD);
		key(ENG_FN, false);
		run(600);
		CHECK(E.spd_i == -2 && E.tl[0].bstep == (baked ? -2 : 0) && !E.bpm_steps);
		key(ENG_T2, true); /* slot 2 reversed, slot 3 at half speed, a Play loop */
		run(20);
		tap(ENG_FWD);
		key(ENG_T2, false);
		key(ENG_T3, true);
		run(20);
		tap(ENG_RWD);
		key(ENG_T3, false);
		tap(ENG_PLAY);
		run(700);
		CHECK(E.slot[1].rev && E.slot[2].half && E.loop_on);
		uint32_t bpm = E.bpm, und = E.underruns;

		for (int b = 0; b < 1500; b++) {
			if (b < 36 && b % 12 % 4 == 0 && b % 12 < 8) { /* Play three times: 4 blocks down, 8 up */
				key(ENG_PLAY, b % 12 == 0);
			}
			step();
			at[0] = at[0] < 0 && E.bpm != bpm ? b : at[0];
			at[1] = at[1] < 0 && !E.loop_on ? b : at[1];
			at[2] = at[2] < 0 && !E.slot[1].rev && !E.slot[2].half ? b : at[2];
			at[3] = at[3] < 0 && E.tl[0].bstep == 0 ? b : at[3];
			for (int n = 0; baked && at[0] >= 0 && n < 4; n++) {
				quiet += E.spd_dip || E.voice[E.slot[n].va].under || E.voice[E.slot[n].va].uf < 1.0f;
			}
		}
		/* (the Play loop is let go by the first of the three taps, as a tap on a latched loop does) */
		CHECK(E.spd_i == 0 && at[0] >= 0 && at[1] <= at[0] && at[2] == at[0] && at[3] == (baked ? at[0] : 0) && !E.rst);
		CHECK(E.nacks == 0 && E.underruns == und && quiet == 0);
		for (int n = 0; n < 4; n++) {
			CHECK(E.voice[E.slot[n].va].ipos == E.tl[0].S && E.voice[E.slot[n].va].dir > 0);
		}
	}
	make_songs();
}

static void test_bake_speed_tracks(void)
{
	lofi_half = true;
	spd_bake_song(0x04, 3);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	play_from_start();
	run_to(60000);
	fn_to(true);
	bk_fader(1, 170);
	run(700);
	int x1 = bk_model();

	CHECK(spd_wash_at(2, 0) && E.nacks == 0);
	bk_fader(1, 0);
	run(700);
	fn_to(false);
	speed_taps(ENG_RWD, 1);
	CHECK(E.tl[0].bstep == -1 && bk_all(0) && E.nacks == 0);
	fn_to(true);
	bk_fader(1, 170); /* raised on the baked step */
	run(700);
	CHECK(spd_wash_at(2, -1) && bk_model() == x1 && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
	key(ENG_FWD, true); /* the freeze, and back */
	run(260);
	CHECK(E.bk.frz && bk_at(0) == -1 && E.tl[0].bstep == -1);
	key(ENG_FWD, false);
	run(1250);
	CHECK(!E.bk.frz && spd_wash_at(2, -1) && E.nacks == 0);
	fn_to(false);
	speed_taps(ENG_FWD, 1); /* the step back with the wash up */
	CHECK(spd_wash_at(2, 0) && bk_model() == x1 && E.nacks == 0 && E.underruns == 0);
	fn_to(true);
	bk_fader(1, 0);
	run(700);
	CHECK(bk_all(0));
	bk_tap(ENG_RWD); /* the wash asked between the tap and its beat */
	CHECK(E.bpm_steps == 1 && E.tl[0].bstep == 0);
	bk_fader(1, 170);
	int over = 0;

	for (int b = 0; b < 900; b++) {
		step();
		over += bk_model() > ENG_CPU_FRAME * 85 / 100;
	}
	CHECK(spd_wash_at(2, -1) && !over && bk_model() == x1 && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
	fn_to(false);
	bk_done();
}

/* On a baked step, the paths that turn or start a song's tracks elsewhere than a speed's tap. */
static uint32_t spd_lba(int j, int n, int step)
{
	const struct eng_song *g = &E.tl[j].song;
	uint32_t nb;

	return step ? eng_spd_track(g, n, 0, step, &nb) : g->stem[n].lba;
}

static bool spd_on(int j, int step)
{
	bool ok = E.tl[j].bstep == step;

	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_voice *v = &E.voice[E.slot[n].va];

		ok = ok && (v->tl != j || (v->lba == spd_lba(j, v->stem, step) && !v->under));
	}
	return ok;
}

/* The guard's step back toward x 1, at once: from a baked step to the next baked one, then to
 * x 1, the stems on that step's tracks and the beat in place.
 */
static void test_speed_baked_guard(void)
{
	spd_song(0x06); /* steps -2 and -1 */
	setup(1, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	play_from_start();
	run(300);
	speed_taps(ENG_RWD, 2);
	CHECK(E.spd_i == -2 && spd_on(0, -2) && E.nacks == 0);
	double off = beat_off();

	guard_voices();
	run(100);
	CHECK(E.spd_i == -1 && spd_on(0, -1) && E.nacks == 1 && E.nk.why == ENG_NK_GUARD && fabs(beat_off() - off) < 1e-4);
	guard_voices();
	run(100);
	CHECK(E.spd_i == 0 && spd_on(0, 0) && E.nacks == 2 && fabs(beat_off() - off) < 1e-4 && P.bad == 0);
	CHECK(E.voice[E.slot[0].va].ipos == E.tl[0].S && E.voice[E.slot[0].va].frac == E.tl[0].sfrac);
	make_songs();
}

/* A tapped tempo is x 1: it takes the song off the baked step's tracks on its beat, read ahead
 * as a step is.
 */
static void test_speed_baked_tap_tempo(void)
{
	spd_song(0x04);
	setup(1, 65536);
	uint8_t pads = E.cfg.pads;

	E.cfg.pads = ENG_PAD_GRAIN;
	play_from_start();
	run(300);
	speed_taps(ENG_RWD, 1);
	CHECK(spd_on(0, -1) && E.nacks == 0);
	E.cfg.pads = pads; /* (draw is not a granular set's) */
	draw_in();
	CHECK(E.draw.on);
	for (int i = 0; i < 4; i++) { /* taps 400 ms apart: 150 BPM */
		key(ENG_VUP, true);
		run(3);
		key(ENG_VUP, false);
		run(197);
	}
	key(ENG_FN, false);
	run(600);
	CHECK(E.tap_bpm == 150u << 16 && E.bpm == 150u << 16 && E.spd_i == 0 && spd_on(0, 0));
	CHECK(E.underruns == 0 && !E.spd_dip && P.bad == 0);
	make_songs();
}

/* A song mixed in while the lead plays a baked step (x 2: such a song fits a song's blocks, so
 * song 1 can be its copy): one that carries the step starts on its tracks at x 1, one that does
 * not is resampled; and the lead's stem mixed back in is on the step's track again.
 */
static void test_speed_baked_add(void)
{
	for (int same = 0; same < 2; same++) {
		spd_song(0x20);
		CHECK(items[0].blocks <= SLEN);
		if (same) {
			memcpy(img + 512 * (size_t)SLEN, img, 512 * (size_t)SLEN);
			items[1].blocks = items[0].blocks;
		}
		setup(1, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		fn_to(true);
		for (int i = 0; i < 3; i++) {
			bk_tap(ENG_FWD); /* stopped: at once */
		}
		fn_to(false);
		play_from_start();
		run(300);
		CHECK(E.spd_i == 3 && spd_on(0, 3) && E.nacks == 0);
		cue_next(1);
		int j = E.cue;

		CHECK(j > 0 && E.tl[j].song.spd == (same ? 0x20 : 0));
		if (j > 0) {
			mix_in(2);
			run(400);
			const struct eng_voice *v = &E.voice[E.slot[2].va];

			CHECK(v->tl == j && !v->under && E.tl[j].bstep == (same ? 3 : 0) && v->lba == spd_lba(j, 2, same ? 3 : 0));
			CHECK(E.tl[j].inc_q == (uint64_t)(same ? 1 : 2) << 32 && spd_on(0, 3));
			CHECK(E.nacks == 0 && E.underruns == 0 && P.bad == 0);
			cue_next(-1); /* and back to the lead's stem: on the step's track again */
			CHECK(E.cue == 0);
			mix_in(2);
			run(400);
			v = &E.voice[E.slot[2].va];
			CHECK(v->tl == 0 && !v->under && v->lba == spd_lba(0, 2, 3) && spd_on(0, 3));
			CHECK(E.nacks == 0 && E.underruns == 0 && P.bad == 0);
		}
		make_songs();
	}
}

/* Every slot taken to a song without the step's tracks while the lead plays a baked step, and
 * back: the song taken is resampled (the tempo stays), and the first song taken back is on the
 * step's tracks again at x 1 (x 2: such a song fits a song's blocks). A read every block and every 4.
 */
static void test_speed_baked_take(void)
{
	for (int lat = 0; lat < 4; lat += 3) {
		spd_song(0x20);
		setup(lat, 65536);
		E.capacity = 2600; /* (at the test card's 1300 the fourth resampled stem at x 2 is refused for the read rate) */
		E.cfg.pads = ENG_PAD_GRAIN;
		fn_to(true);
		for (int i = 0; i < 3; i++) {
			bk_tap(ENG_FWD); /* stopped: at once */
		}
		fn_to(false);
		play_from_start();
		run(300);
		uint32_t bpm = E.bpm;

		CHECK(E.spd_i == 3 && spd_on(0, 3) && E.nacks == 0);
		cue_next(1);
		int j = E.cue;

		CHECK(j > 0 && E.tl[j].song.spd == 0);
		take_all(ENG_FWD);
		run(3000);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(E.voice[E.slot[n].va].tl == j && !E.voice[E.slot[n].va].under);
		}
		CHECK(E.tl[j].bstep == 0 && E.tl[j].inc_q == (uint64_t)2 << 32 && E.bpm == bpm && E.spd_i == 3);
		cue_next(-1);
		CHECK(E.cue == 0);
		take_all(ENG_FWD);
		run(3000);
		for (int n = 0; n < ENG_SLOTS; n++) {
			const struct eng_voice *v = &E.voice[E.slot[n].va];

			CHECK(v->tl == 0 && !v->under && v->lba == spd_lba(0, n, 3));
		}
		CHECK(spd_on(0, 3) && E.bpm == bpm && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
		make_songs();
	}
}

/* Take all is all or nothing: at x 2 on a baked step, four slots on a song without the step's
 * tracks (resampled, twice the blocks) do not fit the device's read rate, nor the test card's
 * (there the fourth slot's crossfade): none goes, one refusal for the reads, one flash, nothing
 * left waiting for a bar.
 */
static void test_take_all_whole(void)
{
	for (int c = 0; c < 2; c++) { /* 900 and 1300 blocks a second */
		spd_song(0x20);
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		fn_to(true);
		for (int i = 0; i < 3; i++) {
			bk_tap(ENG_FWD); /* stopped: at once */
		}
		fn_to(false);
		play_from_start();
		run(300);
		cue_next(1);
		int j = E.cue;
		uint32_t r0 = E.refusals;

		CHECK(j > 0 && E.nacks == 0 && E.spd_i == 3);
		E.capacity = c ? 1300 : 900; /* (from here: the steps up to the baked one are resampled ones) */
		take_all(ENG_FWD);
		run(3000);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(E.voice[E.slot[n].va].tl == 0 && E.slot[n].vb < 0);
		}
		CHECK(E.nacks == 1 && E.nk.why == ENG_NK_READ && E.refusals == r0 + 1 && E.roll == 0 && E.npend == 0 && E.underruns == 0);
		make_songs();
	}
	printf("  take all at x 2 onto a song with no baked speed: refused whole for the reads, once\n");
}

/* The roll held by hand tries a refused step again every bar, and shows the refusal once: at
 * x 2 onto a song with no baked speed the fourth slot's crossfade never fits the test card's
 * read rate. Three slots go with no flash (a step is first asked for a bar ahead, as the one
 * before it fires: refused then, it says nothing and is asked again on its own bar); the fourth's
 * refusal flashes once, on its bar, and in the 8 bars held on after there is no flash more.
 */
static void test_roll_refused_once(void)
{
	spd_song(0x20);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	fn_to(true);
	for (int i = 0; i < 3; i++) {
		bk_tap(ENG_FWD); /* stopped: at once */
	}
	fn_to(false);
	play_from_start();
	run(300);
	cue_next(1);
	int j = E.cue, on = 0;

	CHECK(j > 0 && E.nacks == 0);
	key(ENG_FWD, true); /* held: the roll, a step a bar */
	run(4000);
	for (int n = 0; n < ENG_SLOTS; n++) {
		on += E.voice[E.slot[n].va].tl == j;
	}
	uint32_t nk = E.nacks;

	CHECK(on == 3 && nk == 1 && E.nk.why == ENG_NK_READ && E.roll_again);
	run(8000);
	CHECK(E.nacks == nk && E.roll_again && E.underruns == 0);
	key(ENG_FWD, false);
	run(10);
	make_songs();
}

/* The note track on a baked step: a note is found by the song's place, not the track's frame.
 * The notes end at the song's 4 s; at x 0.75 the track's frame 4 s x 48000 is the song's 3 s.
 */
static void test_speed_baked_notes(void)
{
	static const uint8_t harm[16] = {CH_HARM};

	make_songs();
	song_chord(0, harm, 0);
	song_notes(0);
	spd_tracks(0x04, SLEN);
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
	uint8_t pads = E.cfg.pads;

	E.cfg.pads = ENG_PAD_GRAIN; /* (a chord set has no speed gesture: the step from another set) */
	spd_tap(ENG_RWD);
	E.cfg.pads = pads;
	CHECK(E.spd_i == -1 && E.tl[0].bstep == -1);
	chord_start();
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(50);
	CHECK(E.tl[E.lead].nt.st == 2 && !E.ch.dsp.par && E.tl[E.lead].bstep == -1);
	while (E.tl[E.lead].S < 32 * 6000 + 48000) { /* past the track's frame 4 s x 48000 and a beat: the song's 3.75 s */
		step();
	}
	CHECK(!E.ch.dsp.par);
	while (E.tl[E.lead].S < (32 * 6000 + 24000) * 4 / 3 + 2000) { /* past the song's 4 s and a beat */
		step();
	}
	CHECK(E.ch.dsp.par);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run(400);
	make_songs();
}

/* A ride of the wash on a baked step: every level it lands on is the step's track, never the
 * x 1 wash; and the wash of a 24 kHz song with 6 and with 8 levels (8: a table of 2 blocks; at x 2,
 * where such a song fits the test's card) at its top and at the levels the fader rests on.
 */
static void test_bake_speed_ride(void)
{
	static const struct { uint8_t nb, bits; int8_t step; } set[] = {{3, 0x04, -1}, {6, 0x20, 3}, {8, 0x20, 3}};

	for (unsigned k = 0; k < 3; k++) {
		int nb = set[k].nb, st = set[k].step, x1 = 0, moves = 0, was = nb;
		unsigned seen = 0;

		lofi_half = true;
		spd_bake_song(set[k].bits, nb);
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		fn_to(true);
		for (int i = 0; i < abs(st); i++) {
			bk_tap(st < 0 ? ENG_RWD : ENG_FWD); /* stopped: at once */
		}
		fn_to(false);
		play_from_start();
		run_to(60000);
		CHECK(E.spd_i == st && E.tl[0].bstep == st && bk_all(0) && E.nacks == 0);
		fn_to(true);
		bk_fader(1, 255);
		run(900);
		CHECK(E.bk.cur == nb && spd_wash_at(nb, st) && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
		for (int b = 0; b < 3000; b++) { /* a 2 Hz ride */
			int ph = b % 250, tri = ph < 125 ? ph * 2 : 500 - ph * 2;

			fader(1, tri * 1023 / 250);
			step();
			moves += E.bk.cur != was;
			was = E.bk.cur;
			for (int n = 0; n < 2; n++) {
				x1 += E.voice[E.slot[n].va].lba < spd_lba(0, 0, st); /* a track of x 1 */
			}
		}
		/* (with room for a crossfade a ride moves nothing: the levels then by the fader's rests) */
		CHECK((moves > 4 || nb > 3) && !x1 && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
		for (int i = 0; i < 4; i++) {
			static const uint16_t rest[4] = {420, 920, 410, 715};

			fader(1, rest[i]);
			run(900);
			seen |= 1u << E.bk.cur;
			CHECK(E.bk.cur > 0 && E.bk.cur <= nb && spd_wash_at(E.bk.cur, st) && E.tl[0].bstep == st);
		}
		CHECK(__builtin_popcount(seen) >= 3 && E.nacks == 0 && E.underruns == 0 && P.bad == 0);
		fn_to(false);
		printf("  a wash of %d levels at a baked speed (x %g): a ride of %d moves on the step's tracks\n", nb, eng_spd_q16[st + 3] / 65536.0, moves);
		bk_done();
	}
}

/* The fader's noise on the edge between two wash levels asks for no move: a level is held until
 * the fader is past the edge by more than its noise (20 of 1023, and a quarter of that), however
 * many levels the song has. The margin was a tenth of a level: 17 and 13 counts with 6 and 8
 * levels, under the noise, so a fader at rest on an edge asked for a level on every flicker.
 */
static void test_bake_level_edge(void)
{
	for (int nb = 4; nb <= 8; nb += 2) {
		int asks = 0, was;
		uint32_t lcg = 3;

		lofi_half = true;
		spd_bake_song(0x20, nb);
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		play_from_start();
		run_to(60000);
		fn_to(true);
		bk_fader(1, 255 * 5 / (2 * nb)); /* the edge between levels 2 and 3 */
		run(900);
		was = E.bk.want;
		CHECK(was == 2 || was == 3);
		for (int b = 0; b < 3000; b++) {
			lcg = lcg * 1664525u + 1013904223u;
			fader(1, 1023 * 5 / (2 * nb) - 19 + (int)(lcg >> 16) % 39);
			step();
			asks += E.bk.want != was;
			was = E.bk.want;
		}
		CHECK(asks <= 1 && E.nacks == 0 && E.underruns == 0);
		fader(1, 1023 * 7 / (2 * nb) + 30); /* past the next edge by more than the margin: a move */
		run(900);
		CHECK(E.bk.want == 4 && E.bk.cur == 4);
		fn_to(false);
		bk_done();
	}
	lofi_half = false;
	make_songs();
}

/* A thing asked while a song speed's step waits for its beat point (the owner's song, the wash
 * and the space up, a tap, then the ring / the color / both): counted at the speed the step
 * lands on, so the model is never over the cap, in the wait or after the landing.
 */
static void test_bake_step_wait(void)
{
	static const uint8_t wait[] = {5, 50, 150};
	int waited = 0;

	for (int k = 0; k < 2 * 3 * 3; k++) {
		int ask = k / 2 % 3, over = 0;

		bk_owner();
		fn_to(true);
		bk_fader(1, 255);
		run(700);
		bk_fader(0, 255);
		run(400);
		/* the tap right after a beat point: most of a beat to wait */
		for (int b = 0; b < 400 && (((int64_t)E.M << 32) - E.g0_q) % (int64_t)E.beat_q > (int64_t)ENG_BLOCK << 32; b++) {
			step();
		}
		bk_tap(k & 1 ? ENG_FWD : ENG_RWD);
		run(wait[k / 6]);
		waited += E.bpm_steps != 0;
		if (ask != 1) {
			bk_fader(3, 255);
		}
		if (ask != 0) {
			bk_fader(2, 255);
		}
		for (int b = 0; b < 3000; b++) {
			step();
			over += bk_model() > ENG_CPU_FRAME * 85 / 100;
		}
		CHECK(over == 0 && E.spd_i == (k & 1 ? 1 : -1) && !E.bpm_steps && E.bk.cur == 4 && E.underruns == 0);
		fn_to(false);
		bk_done();
	}
	CHECK(waited == 18); /* (each asked inside the wait) */
	bake_grp = 3;
}

/* The wash with the ring up at a song speed, in either order (the owner's song): the ring's fader
 * up first (resting) and then the wash, or the wash and then the ring: admitted both ways, on the
 * same model after. A washed stem's crossfade takes the ring's last step (no band, not counted)
 * where the others do not make its room, and the ring is back after it.
 */
static void test_bake_ring_order(void)
{
	static const int8_t spd[] = {-2, -1, 1, 2};
	int end[2];

	for (unsigned k = 0; k < sizeof(spd); k++) {
		for (int ring_first = 0; ring_first < 2; ring_first++) {
			int deep = 0;

			bk_owner();
			speed_taps(spd[k] < 0 ? ENG_RWD : ENG_FWD, spd[k] < 0 ? -spd[k] : spd[k]);
			fn_to(true);
			bk_fader(ring_first ? 3 : 1, 255);
			run(ring_first ? 100 : 1500);
			bk_fader(ring_first ? 1 : 3, 255);
			for (int b = 0; b < 4000; b++) {
				step();
				deep = E.gr.lad > deep ? E.gr.lad : deep;
			}
			CHECK(E.spd_i == spd[k] && E.bk.cur == 4 && bk_one_level() && E.gr.bon && !E.gr.bidle && E.gr.lad == 0 &&
			      E.bank.drv == 0x3FF && E.gr.bduck == 0.0f && E.nacks == 0 && E.underruns == 0);
			end[ring_first] = bk_model();
			/* a level move there: the ring's last step for the crossfades, and back */
			int under = 0, steps = 0;

			fader(1, 400);
			for (int b = 0; b < 4000; b++) {
				int was = E.gr.lad;

				step();
				deep = E.gr.lad > deep ? E.gr.lad : deep;
				under += E.gr.lad != 0;
				steps += E.gr.lad != was;
			}
			/* out for the crossfades only: full again 250 ms after the last, each step taken once */
			CHECK(E.bk.cur == 2 && bk_one_level() && E.gr.lad == 0 && E.nacks == 0 && deep <= 4);
			CHECK(under < (int)ENG_MS(650) && steps <= 2 * deep);
			fn_to(false);
			bk_done();
		}
		CHECK(end[0] == end[1] && end[0] <= ENG_CPU_FRAME * 85 / 100);
	}
	bake_grp = 3;
}

/* What is asked for is its end, whatever came up first (the owner's song): the song speed a step,
 * the wash, the ring and space or color, in every order: where the four fit together, one end
 * (the ring on the ladder's step that makes the room), no nack, the model never over the cap. And
 * the wash with space or color up at every speed step: admitted, as the other way round.
 */
static void ord_do(int what, int dev, int spd)
{
	if (what == 0) {
		speed_taps(spd < 0 ? ENG_RWD : ENG_FWD, spd < 0 ? -spd : spd);
		fn_to(true);
	} else {
		bk_fader(what == 1 ? 1 : what == 2 ? 3 : dev, 255);
		run(what == 1 ? 700 : 350);
	}
}

static void test_bake_orders(void)
{
	static const struct {
		int8_t spd, dev;
	} set[] = {{-1, 0}, {-1, 2}, {2, 2}};
	const int cap = ENG_CPU_FRAME * 85 / 100;

	for (unsigned k = 0; k < sizeof(set) / sizeof(set[0]); k++) {
		int end = -1, lad = -1, n = 0;

		for (int o = 0; o < 256; o++) {
			int ord[4] = {o & 3, o >> 2 & 3, o >> 4 & 3, o >> 6}, peak = 0;

			if ((1 << ord[0] | 1 << ord[1] | 1 << ord[2] | 1 << ord[3]) != 15) {
				continue;
			}
			bk_owner();
			fn_to(true);
			for (int i = 0; i < 4; i++) {
				ord_do(ord[i], set[k].dev, set[k].spd);
			}
			for (int b = 0; b < 3500; b++) {
				step();
				peak = b > 100 && bk_model() > peak ? bk_model() : peak;
			}
			end = end < 0 ? bk_model() : end;
			lad = lad < 0 ? E.gr.lad : lad;
			CHECK(E.spd_i == set[k].spd && E.bk.cur == 4 && bk_one_level() && E.gr.bon &&
			      (set[k].dev ? E.gr.con : E.gr.von) && E.nacks == 0 && E.underruns == 0);
			CHECK(bk_model() == end && E.gr.lad == lad && peak <= cap);
			fn_to(false);
			bk_done();
			n++;
		}
		CHECK(n == 24);
		printf("  the song speed %+d, the wash, the ring and %s in 24 orders: one end, the model %d of %d, the ring's ladder at %d, no nack\n",
		       set[k].spd, set[k].dev ? "color" : "space", end, cap, lad);
	}
	for (int spd = -3; spd <= 3; spd++) {
		for (int dev = 1; spd && dev < 4; dev++) { /* space, color, both */
			bk_owner();
			speed_taps(spd < 0 ? ENG_RWD : ENG_FWD, spd < 0 ? -spd : spd);
			fn_to(true);
			if (dev & 1) {
				bk_fader(0, 255);
			}
			if (dev & 2) {
				bk_fader(2, 255);
			}
			run(350);
			bk_fader(1, 255);
			run(1500);
			CHECK(E.spd_i == spd && E.bk.cur == 4 && bk_one_level() && E.nacks == 0 && E.underruns == 0 && bk_model() <= cap);
			fn_to(false);
			bk_done();
		}
	}
	bake_grp = 3;
}

/* A wash move in place with a loop on is back as soon as without one: the blocks past the
 * loop's end were read ahead of the rings the move had emptied (16 requests first: the stems
 * silent 30 ms longer with a read every other block).
 */
static int dip_blocks(bool loop)
{
	int n = 0;

	bk_owner();
	P.lat = 1;
	if (loop) {
		tap(ENG_PLAY);
		run(50);
	}
	speed_taps(ENG_FWD, 2);
	fn_to(true);
	bk_fader(0, 255);
	bk_fader(2, 255);
	run(300);
	fader(1, 700);
	for (int b = 0; b < 1000; b++) {
		step();
		n += E.bk.dip != 0;
	}
	CHECK(E.loop_on == loop && E.bk.cur == 3 && n > 0 && E.nacks == 0 && E.underruns == 0);
	fn_to(false);
	bk_done();
	P.lat = 0;
	return n;
}

static void test_bake_dip_loop(void)
{
	int dry = dip_blocks(false), loop = dip_blocks(true);

	CHECK(loop <= dry + 2);
	printf("  a wash move in place: back in %d blocks, with a loop on %d\n", dry, loop);
}

/* A ride of the wash's fader where there is no room for a crossfade (the owner's song at x 1.5,
 * space and color up): the stems go in place, a cut, and a cut on every level passed would be a
 * tremolo off the beat (it was: 12 a second under a 2 Hz ride). Every such move begins in a
 * block with an eighth note of the master's grid in it, at the level the fader has then: rides
 * of 0.5, 1, 2, 4 and 8 Hz cut in time, two a beat at most (the fast ones rest on no level: the
 * level under the fader at the eighth note); the fader at rest: its level by the
 * next eighth note. A walk, a level every 2 s, lands every level.
 */
static int ride_dips, ride_off;

static bool ride_eighth(void)
{
	int64_t st = (int64_t)(E.beat_q / 2), m = (int64_t)((uint64_t)E.M << 32) - E.g0_q;

	return m / st != (m + ((int64_t)ENG_BLOCK << 32)) / st;
}

/* to just past an eighth note: the next is a rest's 60 ms away and more */
static void ride_past_eighth(void)
{
	while (!ride_eighth()) {
		step();
	}
	run(2);
}

static void ride_run(int blocks)
{
	for (int b = 0; b < blocks; b++) {
		bool was = E.bk.dip != 0, on = ride_eighth();

		step();
		ride_dips += E.bk.dip && !was;
		ride_off += E.bk.dip && !was && !on;
	}
}

static void test_bake_ride(void)
{
	static const uint8_t slow[] = {1, 2, 3, 4, 3, 2, 1, 0};

	static const uint16_t pers[] = {1000, 500, 250, 125, 62}; /* a ride's period, blocks */

	for (unsigned k = 0; k < 5; k++) {
		int per = pers[k], eighths = 0;

		bk_owner();
		speed_taps(ENG_FWD, 2);
		fn_to(true);
		bk_fader(0, 255);
		bk_fader(2, 255);
		run(300);
		ride_dips = ride_off = 0;
		for (int b = 0; b < 3000; b++) {
			int ph = b % per, tri = ph < per / 2 ? ph * 2 : 2 * per - ph * 2;

			fader(1, tri * 1023 / per);
			eighths += ride_eighth();
			ride_run(1);
		}
		CHECK(ride_dips > eighths / 2 && ride_dips <= eighths && ride_off == 0 && E.nacks == 0 && E.underruns == 0);
		printf("  a %g Hz ride of the wash with no room, 6 s: %d cuts, all on the %d eighth notes\n", 500.0 / per, ride_dips, eighths);
		fader(1, 700); /* the fader comes to rest: level 3 by the next eighth note */
		ride_run((int)(E.beat_q >> 33) / ENG_BLOCK + 30);
		CHECK(E.bk.cur == 3 && bk_one_level() && ride_off == 0 && E.nacks == 0 && E.underruns == 0);
		fn_to(false);
		bk_done();
	}
	/* with room the same hand gets the same answer: a ride that rests on no level (4 and 8 Hz) goes
	 * in place on the eighth notes (it moved nothing at all: a crossfade waited for a rest that
	 * never came); one that rests (0.5 and 1 Hz) crossfades, no cut
	 */
	for (unsigned k = 0; k < 4; k++) {
		int per = k < 2 ? pers[k] : 220 >> (k - 2), eighths = 0, levels = 0, was = 0; /* (not an eighth note's length: the same level on each) */

		bk_owner();
		fn_to(true);
		run(300);
		ride_dips = ride_off = 0;
		for (int b = 0; b < 3000; b++) {
			int ph = b % per, tri = ph < per / 2 ? ph * 2 : 2 * per - ph * 2;

			fader(1, tri * 1023 / per);
			eighths += ride_eighth();
			ride_run(1);
			levels += E.bk.cur != was;
			was = E.bk.cur;
		}
		if (k < 2) {
			CHECK(ride_dips == 0 && levels >= 10 && E.nacks == 0 && E.underruns == 0);
		} else {
			CHECK(ride_dips > eighths / 2 && ride_dips <= eighths && ride_off == 0 && E.nacks == 0 && E.underruns == 0);
		}
		printf("  a %g Hz ride of the wash with room, 6 s: %d levels, %d cuts\n", 500.0 / per, levels, ride_dips);
		fn_to(false);
		bk_done();
	}
	bk_owner(); /* one throw of 200 ms to the top across an eighth note is no ride: a crossfade when it rests */
	fn_to(true);
	run(300);
	ride_past_eighth();
	run((int)(E.beat_q >> 33) / ENG_BLOCK - 52);
	ride_dips = 0;
	for (int b = 1; b <= 100; b++) {
		fader(1, b * 1023 / 100);
		ride_run(1);
	}
	ride_run(600);
	CHECK(ride_dips == 0 && E.bk.cur == 4 && bk_one_level() && E.nacks == 0);
	fader(1, 700);
	run(1000);
	CHECK(E.bk.cur == 3 && bk_one_level() && E.nacks == 0);
	fn_to(false);
	bk_done();
	bk_owner();
	speed_taps(ENG_FWD, 2);
	fn_to(true);
	bk_fader(0, 255);
	bk_fader(2, 255);
	run(300);
	ride_dips = 0;
	fader(1, 0);
	for (unsigned i = 0; i < sizeof(slow); i++) {
		fader(1, slow[i] * 1023 / 4);
		ride_run(1000);
		CHECK(E.bk.cur == slow[i] && bk_one_level() && !E.bk.st);
	}
	CHECK(ride_dips == (int)sizeof(slow) && E.nacks == 0 && E.underruns == 0);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* A ride never takes the ring out (the owner's song at x 1.5 with the ring up: a level's
 * crossfade has room only with the ring out). A move asked while the wash's fader is on its way
 * goes in place on the eighth note, the ring untouched, at any ride's rate (a slow ride went by
 * crossfades with the ring out for all of it, a fast one moved nothing). A move the fader has
 * rested on takes the ring out for its crossfade, and the ring comes back.
 */
static void test_bake_ride_ring(void)
{
	static const uint16_t pers[] = {1000, 250, 62}; /* a ride's period, blocks: 0.5, 2, 8 Hz */

	for (unsigned k = 0; k < 3; k++) {
		int per = pers[k], eighths = 0, gone = 0, xf = 0;

		bk_owner();
		speed_taps(ENG_FWD, 2);
		fn_to(true);
		bk_fader(3, 255);
		bk_fader(1, 128);
		run(1500);
		CHECK(E.gr.bon && E.gr.lad == 0 && E.bk.cur == 2 && E.nacks == 0);
		ride_dips = ride_off = 0;
		for (int b = 0; b < 3000; b++) {
			int ph = b % per, tri = ph < per / 2 ? ph * 2 : 2 * per - ph * 2;

			fader(1, tri * 1023 / per);
			eighths += ride_eighth();
			ride_run(1);
			gone += E.gr.lad != 0;
			for (int n = 0; n < ENG_SLOTS; n++) {
				xf += E.slot[n].vb >= 0;
			}
		}
		CHECK(ride_dips > eighths / 2 && ride_off == 0 && !gone && !xf && E.nacks == 0 && E.underruns == 0);
		ride_past_eighth();
		fader(1, E.bk.cur >= 3 ? 300 : 900); /* and comes to rest on another level: its crossfade, the ring out for it */
		for (int b = 0; b < 1500; b++) {
			step();
			gone += E.gr.lad != 0;
			for (int n = 0; n < ENG_SLOTS; n++) {
				xf += E.slot[n].vb >= 0;
			}
		}
		CHECK(gone && xf && E.gr.lad == 0 && bk_one_level() && !E.bk.st && E.nacks == 0 && E.underruns == 0);
		fn_to(false);
		bk_done();
	}
}

/* The wash's layer finds its faders where they stood as volumes, and takes one only by a
 * deliberate move: 20 of 1023 away for 3 blocks. One pulled down is not taken on its way (its
 * device came up near full for the length of the pull: the color 4 dB up over the whole mix):
 * at the bottom, or turned up again, or where it has rested ("this much": 110 ms after a pull
 * at a hand's speed, 250 ms after a creep). Taken by any
 * of these a device's amount goes to its fader 2 of 255 a block from where it is, the fader
 * moving on or not; the wash's level goes there by its move. A spike of one scan, a drift and
 * noise inside the 20 take nothing. Space, the wash's level, color and ring; the devices on the
 * whole mix and on the wash only.
 */
static bool pull_up(int n)
{
	return n == 0 ? E.gr.von : n == 1 ? E.bk.want != 0 : n == 2 ? E.gr.con : E.gr.bon;
}

/* fader n at f (of 255) in the layer: the wash's fader as it is, a device's amount in its first scene (half) */
#define AMT(n, f) ((n) == 1 ? (f) : (f) / 2)

static int pull_step; /* the largest step of fader n's amount in a block, since pull_begin */
static int pull_was;

static void pull_begin(int n)
{
	pull_step = 0;
	pull_was = E.bk.v[n];
}

static void pull_run(int n, int blocks)
{
	for (int b = 0; b < blocks; b++) {
		step();
		int d = E.bk.v[n] - pull_was;

		pull_step = d > pull_step ? d : -d > pull_step ? -d : pull_step;
		pull_was = E.bk.v[n];
	}
}

/* Fader n from 1000 to 0 in ms, an event a block, with a pause of hes blocks at 600: was
 * anything taken or up on the way (above the bottom's 20 of 1023), or left up at the end?
 */
static int pull_steady(int n, int ms, int hes)
{
	int up = 0, blocks = ms / 2;

	fn_to(true);
	no_thaw();
	for (int b = 0; b <= blocks; b++) {
		int v = 1000 - 1000 * b / blocks;

		fader(n, v);
		run(1);
		up += v > 20 && (E.bk.v[n] != 0 || pull_up(n) || !E.slot[n].mwait); /* (the last 20: taken, the fader's) */
		for (int k = 0; v <= 600 && hes && k < hes; k++) {
			run(1);
			up += E.bk.v[n] != 0 || !E.slot[n].mwait;
		}
		hes = v <= 600 ? 0 : hes;
	}
	run(100);
	up += E.bk.v[n] != 0 || pull_up(n);
	fn_to(false);
	run(100);
	faders(1023, 1023, 1023, 1023);
	run(50);
	return up;
}

static void pull_setup(int k)
{
	bake_grp = 12;
	bk_setup(2, true);
	E.cfg.w_grp = k >= 4;
	fn_to(true);
	no_thaw();
}

/* A pull that slows into its stop is a hand's: it moved at a hand's speed within the last
 * 300 ms, so it is taken 110 ms after its last step (its last two steps came slowly, and it
 * waited a creep's 250 ms: late under the hand). A creep, never fast, waits the 250 ms.
 * Returns the blocks from the pull's last step (20 counts further down) to the take.
 */
static int pull_ease(int n, int blocks, bool ease)
{
	int last = -1, taken = -1;
	uint32_t at = 0;

	pull_setup(n);
	fader(n, 1000);
	run(50);
	for (int b = 1; b <= blocks + 300 && taken < 0; b++) {
		float u = b >= blocks ? 1.0f : (float)b / (float)blocks;
		int v = 1000 - (int)lrintf(500.0f * (ease ? 1.0f - (1.0f - u) * (1.0f - u) : u));

		fader(n, v);
		run(1);
		last = E.bk.pull[n] && E.bk.pull[n] != at ? b : last; /* (the take clears it) */
		at = E.bk.pull[n] ? E.bk.pull[n] : at;
		taken = !E.slot[n].mwait ? b : taken;
	}
	CHECK(last > 0 && taken > 0 && E.nacks == 0);
	fn_to(false);
	bk_done();
	bake_grp = 3;
	return taken - last;
}

/* A spike is no move: a waiting fader 60 counts off for up to 12 ms (a contact's glitch) takes
 * nothing, once or every 100 ms for 3 s (spikes do not add up); it took the fader from 6 ms on,
 * its device to full over 250 ms. A move that stays is taken.
 */
static void test_bake_pull_spike(void)
{
	for (int w = 1; w <= 6; w++) {
		int taken = 0;

		pull_setup(2);
		fader(2, 1023);
		run(50);
		for (int b = 0; b < 1500; b++) {
			fader(2, b % 50 < w ? 963 : 1023);
			step();
			taken += !E.slot[2].mwait || E.bk.pull[2] || E.bk.v[2];
		}
		CHECK(taken == 0 && E.nacks == 0);
		fader(2, 963); /* ... and it stays there: a pull, taken after its rest */
		run(150);
		CHECK(!E.slot[2].mwait);
		fn_to(false);
		bk_done();
		bake_grp = 3;
	}
}

/* Function let go before a pull is taken (60 ms after its stop, inside its rest): the pull is
 * taken then, and its device glides to the fader with Function up (the pull was lost: back in
 * the layer the device stood at 0 with its fader at 125).
 */
static void test_bake_pull_fn_up(void)
{
	for (int n = 0; n < 4; n += 2) {
		pull_setup(n);
		fader(n, 1000);
		run(50);
		for (int v = 1000; v >= 500; v -= 20) {
			fader(n, v);
			run(2);
		}
		run(30);
		CHECK(E.slot[n].mwait && E.bk.pull[n] && E.bk.v[n] == 0);
		pull_begin(n);
		key(ENG_FN, false);
		pull_run(n, 100);
		CHECK(E.ctx == 0 && !E.slot[n].mwait && E.bk.v[n] == AMT(n, 125) && pull_step <= 2 && E.nacks == 0);
		fn_to(true);
		pull_run(n, 100);
		CHECK(E.bk.v[n] == AMT(n, 125) && pull_step <= 2);
		fn_to(false);
		bk_done();
		bake_grp = 3;
	}
}

static void test_bake_pull_ease(void)
{
	int hand = pull_ease(0, 400, true), creep = pull_ease(0, 1500, false);

	CHECK(hand >= 55 && hand <= 57 && creep >= 125 && creep <= 127);
	printf("  a pull that slows into its stop over 800 ms: taken %d ms after its last step; a creep of 3 s: %d ms\n", 2 * hand, 2 * creep);
}

static void test_bake_pull(void)
{
	uint32_t lcg = 1;

	for (int k = 0; k < 8; k++) {
		int n = k & 3, up = 0;

		/* down from the top to the bottom: nothing on the way, taken there */
		pull_setup(k);
		for (int v = 1000; v >= 0; v -= 40) {
			fader(n, v);
			run(2);
			up += v > 20 && (E.bk.v[n] != 0 || pull_up(n) || !E.slot[n].mwait);
		}
		run(100);
		CHECK(up == 0 && !E.slot[n].mwait && E.bk.v[n] == 0 && !pull_up(n) && E.nacks == 0);
		pull_begin(n);
		fader(n, 500); /* ... and it is the fader's from there */
		pull_run(n, 100);
		CHECK(E.bk.v[n] == AMT(n, 125) && pull_up(n) && (n == 1 || pull_step <= 8)); /* (it follows the fader) */
		fn_to(false);
		run(300);
		/* down part of the way, then up: taken once it is 20 above the lowest place */
		faders(1023, 1023, 1023, 1023);
		run(50);
		fn_to(true);
		no_thaw();
		for (int v = 1000; v >= 600; v -= 40) {
			fader(n, v);
			run(2);
		}
		run(4);
		fader(n, 615);
		run(6);
		CHECK(E.slot[n].mwait && E.bk.v[n] == AMT(n, 125));
		pull_begin(n);
		fader(n, 625);
		pull_run(n, 10);
		CHECK(!E.slot[n].mwait);
		pull_run(n, 100);
		CHECK(E.bk.v[n] == AMT(n, 625 >> 2) && (n == 1 || pull_step <= 2));
		fn_to(false);
		bk_done();
		bk_setup(2, true);
		E.cfg.w_grp = k >= 4;
		/* a steady pull to the bottom in 1 s, 4 s and 8 s, and one that stops 80 ms on its way:
		 * not taken, nothing up; slower than 20 of 1023 in 250 ms it rests: one of 20 s is taken
		 */
		CHECK(pull_steady(n, 1000, 0) == 0);
		CHECK(pull_steady(n, 4000, 0) == 0);
		CHECK(pull_steady(n, 8000, 0) == 0);
		CHECK(pull_steady(n, 1000, 40) == 0);
		CHECK(pull_steady(n, 20000, 0) > 0);
		bk_done();
		/* down to the middle and left there: taken after the rest, the amount gliding in */
		pull_setup(k);
		for (int v = 1000; v >= 520; v -= 40) {
			fader(n, v);
			run(2);
		}
		run(50); /* (a pull at a hand's speed: taken 110 ms after its last step) */
		CHECK(E.slot[n].mwait && E.bk.v[n] == 0 && !pull_up(n));
		int over = 0, b = 0;

		pull_begin(n);
		for (; b < 300 && E.bk.v[n] != AMT(n, 130); b++) {
			pull_run(n, 1);
			over += E.bk.v[n] > AMT(n, 130);
		}
		run(200);
		CHECK(!E.slot[n].mwait && E.bk.v[n] == AMT(n, 130) && pull_up(n) && over == 0 && E.nacks == 0);
		/* (a device's amount is half its fader in the first scene: 65, at 2 a block) */
		CHECK(n == 1 ? b <= 20 && E.bk.cur == 1 && E.bk.want == 1 : b >= 33 && b <= 43 && pull_step <= 2);
		/* Function let go and held again, the fader down from there and left: its amount goes
		 * there from where it is (it glided up from 0: the device out for a block, the ring off)
		 */
		fn_to(false);
		run(50);
		fn_to(true);
		no_thaw();
		pull_begin(n);
		fader(n, 300);
		for (b = 0, over = 0; b < 300; b++) {
			pull_run(n, 1);
			over += E.bk.v[n] < AMT(n, 75) || !pull_up(n);
		}
		CHECK(E.bk.v[n] == AMT(n, 75) && over == 0 && (n == 1 || pull_step <= 2));
		fn_to(false);
		run(100);
		faders(1023, 1023, 1023, 1023);
		run(50);
		bk_done();
		/* a pull that rests 130 ms on its way and goes on (a clear stop): taken at the rest, and
		 * the amount goes to the hand from there with no step
		 */
		pull_setup(k);
		pull_begin(n);
		for (int v = 1000; v >= 500; v -= 4) {
			fader(n, v);
			pull_run(n, v == 800 ? 65 : 1);
		}
		pull_run(n, 300);
		CHECK(!E.slot[n].mwait && E.bk.v[n] == AMT(n, 125) && (n == 1 || pull_step <= 2));
		fn_to(false);
		bk_done();
		/* up from where it stands: taken 20 above it */
		bk_setup(2, true);
		E.cfg.w_grp = k >= 4;
		fader(n, 300);
		run(50);
		fn_to(true);
		no_thaw();
		fader(n, 315);
		run(6);
		CHECK(E.slot[n].mwait && E.bk.v[n] == 0);
		pull_begin(n);
		fader(n, 330);
		pull_run(n, 100);
		CHECK(!E.slot[n].mwait && E.bk.v[n] == AMT(n, 330 >> 2) && E.nacks == 0 && (n == 1 || pull_step <= 2));
		fn_to(false);
		bk_done();
		/* no move: a spike of 30 for one scan; a drift of 43 in 10 s; noise of +-8, 10 s */
		pull_setup(k);
		run(200);
		fader(n, 993);
		run(1);
		fader(n, 1023);
		run(500);
		CHECK(E.slot[n].mwait && E.bk.v[n] == 0 && !pull_up(n));
		for (b = 0; b < 5000; b++) {
			fader(n, 1023 - 43 * b / 5000);
			run(1);
		}
		CHECK(E.slot[n].mwait && E.bk.v[n] == 0 && !pull_up(n));
		for (b = 0; b < 5000; b++) {
			lcg = lcg * 1664525u + 1013904223u;
			fader(n, 980 - 8 + (int)(lcg >> 16) % 17);
			run(1);
		}
		CHECK(E.slot[n].mwait && E.bk.v[n] == 0 && !pull_up(n) && E.nacks == 0);
		fn_to(false);
		bk_done();
	}
	bake_grp = 3;
}

/* The drift, the floor under the movers: with the wash's layer there (a song with bakes) the
 * space's wet, the color's amounts and the ring's wet are never still: each within its depth of
 * where the fader has it (10, 8, 10 %), most of that way inside a minute, and nothing asked: the
 * model stands, no nack. A device at its bottom is not moved, nor anything on a song with no bake.
 */
static float drift_off(int id, int p)
{
	float off = 0.0f;

	for (int i = 0; i < E.nlk; i++) {
		off += E.lk[i].id == id && E.lk[i].p == p ? E.lk[i].off : 0.0f;
	}
	return off;
}

static void test_bake_drift(void)
{
	static const uint8_t none[6] = {0};
	float lo[3] = {1.0f, 1.0f, 1.0f}, hi[3] = {-1.0f, -1.0f, -1.0f};
	int model;

	bake_grp = 12;
	bk_setup(2, true);
	movers(none);
	fn_to(true);
	bk_fader(1, 255);
	bk_fader(0, 255);
	bk_fader(2, 255);
	bk_fader(3, 255);
	fn_to(false);
	run(1500);
	model = bk_model();
	CHECK(E.gr.von && E.gr.con && E.gr.bon && E.bk.cur == 2);
	for (int b = 0; b < 30000; b++) {
		float v[3];

		step();
		v[0] = drift_off(ENG_FX_VERB, 8) / E.fx[ENG_FX_VERB].k[8];
		v[1] = drift_off(ENG_FX_COLOR, 0) / E.fx[ENG_FX_COLOR].k[0];
		v[2] = E.mv_ring;
		for (int i = 0; i < 3; i++) {
			lo[i] = v[i] < lo[i] ? v[i] : lo[i];
			hi[i] = v[i] > hi[i] ? v[i] : hi[i];
		}
		if (bk_model() != model) {
			model = -1;
		}
	}
	CHECK(lo[0] >= -0.2001f && hi[0] <= 0.0f && hi[0] - lo[0] > 0.19f); /* (never above the fader's amount) */
	CHECK(lo[1] >= -0.1601f && hi[1] <= 0.0f && hi[1] - lo[1] > 0.15f);
	CHECK(lo[2] >= -0.2001f && hi[2] <= 0.0f && hi[2] - lo[2] > 0.19f);
	CHECK(model > 0 && model <= ENG_CPU_FRAME * 85 / 100 && E.nacks == 0 && E.underruns == 0);
	printf("  the drift over a minute: the space's wet %+.3f .. %+.3f of its amount, the color %+.3f .. %+.3f, the ring %+.3f .. %+.3f; the model %d throughout\n",
	       (double)lo[0], (double)hi[0], (double)lo[1], (double)hi[1], (double)lo[2], (double)hi[2], model);
	/* the space's fader at its bottom: not moved */
	fn_to(true);
	bk_fader(0, 0);
	fn_to(false);
	run(500);
	CHECK(drift_off(ENG_FX_VERB, 8) == 0.0f && E.nacks == 0);
	bk_done();
	/* a song with no bake: nothing */
	bk_setup(0, true);
	run(500);
	CHECK(E.nlk == 0 && E.mv_ring == 0.0f);
	bk_done();
	bake_grp = 3;
}

/* A tempo change with an action waiting for its bar (the owner's song, Function + Track 2 tapped
 * 0.3 and 0.8 of a bar in: the layer's bar loop; then a speed step by the guard, at once, or by
 * the hand, on the next beat): the loop starts on the bar it was tapped for, the song where that
 * bar is, at the new tempo. The song's place is the measure: a bar line's does not move with the tempo.
 */
static int64_t pend_loop(void)
{
	for (int i = 0; i < E.npend; i++) {
		if (E.pend[i].act == 1) {
			return E.pend[i].at;
		}
	}
	return -1;
}

static int64_t next_bar_m(void)
{
	int64_t org = E.g0_q - (int64_t)E.g0_k * (int64_t)E.beat_q, st = (int64_t)E.beat_q * E.bpb;

	return (org + (((int64_t)((uint64_t)E.M << 32) - org) / st + 1) * st) >> 32;
}

static void test_retime(void)
{
	static const int8_t from[] = {1, 2, -1, -2};
	double worst = 0.0;

	for (unsigned k = 0; k < 2 * sizeof(from); k++) {
		for (int late = 0; late < 2; late++) {
			bool hand = k >= sizeof(from);
			int f = from[k % sizeof(from)];
			double bar, target, got, beat;
			int64_t at;

			bk_owner();
			speed_taps(f < 0 ? ENG_RWD : ENG_FWD, f < 0 ? -f : f);
			run(700);
			bar = (double)E.beat_q * E.bpb / 4294967296.0;
			run_to(next_bar_m() + (int64_t)(bar * (late ? 0.8 : 0.3)));
			fn_to(true);
			tap(ENG_T2);
			at = pend_loop();
			CHECK(at > E.M && E.spd_i == f);
			target = (double)E.tl[0].S + (double)(at - E.M) * (double)E.tl[0].inc_q / 4294967296.0;
			if (hand) {
				bk_tap(f < 0 ? ENG_FWD : ENG_RWD);
			} else {
				guard_voices();
			}
			fn_to(false);
			for (int b = 0; b < 4000 && !E.loop_on; b++) {
				step();
			}
			beat = (double)E.beat_q / 4294967296.0 * (double)E.tl[0].inc_q / 4294967296.0;
			got = ((double)E.tl[0].S - target) / beat;
			CHECK(E.loop_on && E.spd_i == (f < 0 ? f + 1 : f - 1) && got > -0.01 && got < 0.01);
			worst = fabs(got) > worst ? fabs(got) : worst;
			bk_done();
		}
	}
	printf("  a speed step (the guard's, the hand's) with the bar loop waiting: the loop starts on its bar, at most %.4f beat off\n", worst);
	bake_grp = 3;
}

/* A roll pad held across a speed step (the owner's song, its pads made loop rolls after the speed
 * was set; Function + Track 1 and 3, the guard's step inside the roll): at the release the songs
 * go on where the same run without the roll has them.
 */
static void test_roll_slip(void)
{
	static const int8_t from[] = {2, 1, -1, -2};
	double worst = 0.0;

	for (unsigned k = 0; k < 2 * sizeof(from); k++) {
		int f = from[k / 2], pad = k & 1 ? ENG_T3 : ENG_T1;
		int64_t place[2];
		double beat = 0.0;

		for (int roll = 0; roll < 2; roll++) {
			bk_owner();
			speed_taps(f < 0 ? ENG_RWD : ENG_FWD, f < 0 ? -f : f);
			run(300);
			E.cfg.pads = ENG_PAD_ROLL;
			fn_to(true);
			if (roll) {
				key(pad, true);
			}
			run(200);
			CHECK(E.spd_i == f && E.loop_on == (roll != 0));
			guard_voices();
			run(2000);
			CHECK(E.spd_i == (f < 0 ? f + 1 : f - 1));
			if (roll) {
				key(pad, false);
			}
			run(1500);
			CHECK(!E.loop_on);
			place[roll] = E.tl[0].S;
			beat = (double)E.beat_q / 4294967296.0 * (double)E.tl[0].inc_q / 4294967296.0;
			fn_to(false);
			bk_done();
		}
		double d = fabs((double)(place[1] - place[0])) / beat;

		CHECK(d < 0.01);
		worst = d > worst ? d : worst;
	}
	printf("  a roll pad held across the guard's speed step: the songs rejoin at most %.4f beat from where they would be\n", worst);
	bake_grp = 3;
}

/* The ring with nothing to ring on is neither run nor counted; its tail rings out first. */
static void test_bake_ring_rest(void)
{
	int rest, tail = 0;

	bk_owner();
	rest = bk_model();
	fn_to(true);
	bk_fader(3, 255);
	run(50);
	CHECK(E.gr.bon && E.gr.bidle && bk_model() == rest && E.nacks == 0);
	/* the wash up: the ring is asked for with the first stem's move, and runs */
	bk_fader(1, 255);
	run(1500);
	CHECK(E.bk.cur == 4 && !E.gr.bidle && bk_model() == rest + ENG_BANK_CY && E.nacks == 0);
	/* the wash down: the ring runs on until its tail is over, then rests */
	bk_fader(1, 0);
	for (int b = 0; b < 6000 && !(E.bk.cur == 0 && !E.bk.st && E.gr.bidle); b++) {
		step();
		tail += E.bk.cur == 0 && !E.bk.st && bk_at(2) == 0 && bk_at(3) == 0;
	}
	CHECK(E.gr.bidle && tail > 100 && E.bank.peak == 0.0f && bk_model() == rest && E.nacks == 0 && E.underruns == 0);
	/* the ring's fader to its bottom at rest: off, and gone from the wash's bus */
	bk_fader(3, 0);
	run(50);
	CHECK(!E.gr.bon && E.bank.w1 == 0.0f);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* The ring's shedding ladder hides the refusals of a full layer: the owner's song with space,
 * color and ring up, the wash moved up, between levels and down. The model's worst, and the
 * ladder's deepest step, over blocks more.
 */
static int lad_worst, lad_deep;

static void lad_run(int blocks)
{
	for (int b = 0; b < blocks; b++) {
		step();
		lad_worst = bk_model() > lad_worst ? bk_model() : lad_worst;
		lad_deep = E.gr.lad > lad_deep ? E.gr.lad : lad_deep;
	}
}

static void lad_fader(int n, int v)
{
	fader(n, 4 * v);
	lad_run(4);
}

static void test_bake_ladder(void)
{
	static const uint8_t walk[] = {255, 100, 180, 40, 255, 0}; /* levels 4, 2, 3, 1, 4, dry */
	int rest;

	bk_owner();
	fn_to(true);
	bk_fader(0, 255);
	bk_fader(2, 255);
	bk_fader(3, 255);
	run(300);
	rest = bk_model();
	CHECK(E.gr.von && E.gr.con && E.gr.bon && E.gr.bidle && E.gr.lad == 0 && E.nacks == 0);
	bk_fader(1, 0);
	lad_worst = lad_deep = 0;
	for (unsigned i = 0; i < sizeof(walk); i++) {
		int deep0 = lad_deep;

		lad_fader(1, walk[i]);
		lad_run(1500);
		lad_deep = lad_deep > deep0 ? lad_deep : deep0;
		CHECK(E.nacks == 0 && E.underruns == 0 && !E.bk.st && bk_one_level() && E.gr.lad == 0 && !E.bank.half && E.bank.drv == 0x3FF);
		CHECK(E.bk.cur == (walk[i] * 4 + 127) / 255 && bk_at(2) == E.bk.cur && bk_at(3) == E.bk.cur);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(E.slot[n].va >= 0 && !E.slot[n].cut && E.slot[n].mute.v == 1.0f);
		}
	}
	CHECK(lad_deep == 1 && lad_worst <= ENG_CPU_FRAME * 85 / 100 && lad_worst > rest + ENG_BANK_CY);
	printf("  the ring's ladder: space + color + ring up, the wash up, 4 moves between levels and down: 0 refusals, the model %d at most of %d, the ladder's step %d at most and 0 after each move (dry, the ring resting: %d)\n",
	       lad_worst, ENG_CPU_FRAME * 85 / 100, lad_deep, rest);
	/* 30 cycles less room: a move is 45 over, the ladder's step 2 (50) makes it a fade later */
	E.cfg.cost[ENG_CY_LIMIT] = (uint16_t)(E.cfg.cost[ENG_CY_LIMIT] + 30);
	lad_worst = lad_deep = 0;
	ride_past_eighth(); /* (the fader rests before the next eighth note: a move in a ride goes in place) */
	lad_fader(1, 255);
	lad_run(1500);
	CHECK(E.bk.cur == 4 && bk_one_level() && E.nacks == 0 && lad_deep == 2 && E.gr.lad == 0 &&
	      lad_worst <= ENG_CPU_FRAME * 85 / 100);
	ride_past_eighth();
	lad_fader(1, 0);
	lad_run(1500);
	CHECK(E.bk.cur == 0 && bk_one_level() && E.nacks == 0 && lad_deep == 2 && lad_worst <= ENG_CPU_FRAME * 85 / 100);
	E.cfg.cost[ENG_CY_LIMIT] = (uint16_t)(E.cfg.cost[ENG_CY_LIMIT] - 30);
	/* the guard: a step down the ladder, no flash, nothing faded or cut; back after 10 s */
	lad_fader(1, 255);
	lad_run(1500);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(E.gr.lad == 1 && E.bank.half && E.nacks == 0 && E.cpu_fades == 0 && E.gr.bon && E.gr.von && E.gr.con);
	run(1500);
	CHECK(E.gr.lad == 1);
	run(6200);
	CHECK(E.gr.lad == 0 && !E.bank.half);
	/* the ladder used up: the guard goes on as before (a granular set: the ring is the first to go) */
	guard_ladder();
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(14);
	CHECK(!E.gr.bon && E.gr.bref && E.cpu_fades == 1 && E.nacks == 1 && E.gr.lad == 0);
	fn_to(false);
	bk_done();
	/* a third device coming up while a washed stem crossfades: the ladder, no refusal */
	bk_owner();
	fn_to(true);
	bk_fader(0, 255);
	bk_fader(3, 255);
	bk_fader(1, 255);
	run(1500);
	CHECK(E.bk.cur == 4 && E.gr.von && E.gr.bon && !E.gr.con && E.gr.lad == 0);
	fader(1, 400);
	for (int b = 0; b < 400 && E.slot[2].vb < 0 && E.slot[3].vb < 0; b++) {
		step();
	}
	lad_worst = lad_deep = 0;
	fader(2, 0);
	lad_run(8);
	lad_fader(2, 255);
	CHECK(E.gr.con && E.gr.lad == 1 && E.nacks == 0);
	lad_run(1500);
	CHECK(E.bk.cur == 2 && bk_one_level() && E.gr.con && E.gr.lad == 0 && E.nacks == 0 && lad_deep == 1 &&
	      lad_worst <= ENG_CPU_FRAME * 85 / 100);
	fn_to(false);
	bk_done();
	/* the same with 30 cycles less room: step 1 is 5 short, the color waits for the bands let go */
	bk_owner();
	E.cfg.cost[ENG_CY_LIMIT] = (uint16_t)(E.cfg.cost[ENG_CY_LIMIT] + 30);
	fn_to(true);
	bk_fader(0, 255);
	bk_fader(3, 255);
	bk_fader(1, 255);
	run(1500);
	fader(1, 400);
	for (int b = 0; b < 400 && E.slot[2].vb < 0 && E.slot[3].vb < 0; b++) {
		step();
	}
	lad_worst = lad_deep = 0;
	fader(2, 0);
	lad_run(8);
	lad_fader(2, 255);
	CHECK(!E.gr.con && !E.gr.cref && E.gr.lad_dev && E.gr.lad > 1 && E.nacks == 0);
	lad_run(FX_BANK_FADE);
	CHECK(E.gr.con && E.nacks == 0);
	lad_run(1500);
	CHECK(E.bk.cur == 2 && bk_one_level() && E.gr.con && E.gr.lad == 0 && E.nacks == 0 &&
	      lad_worst <= ENG_CPU_FRAME * 85 / 100);
	printf("  the ring's ladder, 30 less room: a device waits %d ms for the bands let go (step %d)\n", 2 * FX_BANK_FADE, lad_deep);
	fn_to(false);
	bk_done();
	bake_grp = 3;
}

/* A resampling lo-fi voice, sample for sample as pinned from the engine before its history steps
 * were fused: every song speed step, forward and with two slots reversed, one at half speed, over
 * a 1-bar loop's jumps; a 24 kHz and a 48 kHz mix.
 */
static void test_lofi_resample(void)
{
	static const uint32_t pin[2][7] = {
		{0x2211e4abu, 0xdd5fad64u, 0xbb8d3022u, 0xc0eb4fbau, 0x3c30343au, 0x63c68dadu, 0x21ffc4acu},
		{0xf36b37c9u, 0x3a65df39u, 0x61d57fdfu, 0x12d96a08u, 0x5d53b12bu, 0x0d890be8u, 0xb22cecffu},
	};
	int bad = 0, same = 0;

	for (int mix = 0; mix < 2; mix++) {
		for (int s = -3; s <= 3; s++) {
			uint32_t h = 2166136261u;

			lofi_sh = 1;
			make_songs();
			lofi_sh = 0;
			lofi_half = mix == 0;
			setup(0, 65536);
			lofi_half = false;
			E.cfg.pads = ENG_PAD_GRAIN; /* (Function + rocker taps: the song speed) */
			play_from_start();
			run(300);
			fn_to(true);
			for (int i = 0; i < (s < 0 ? -s : s); i++) {
				bk_tap(s < 0 ? ENG_RWD : ENG_FWD);
				run(400);
			}
			fn_to(false);
			CHECK(E.spd_i == s && E.nacks == 0);
			for (int b = 0; b < 1500; b++) { /* (a bar or more in at every speed: slot 2 can be reversed) */
				step();
				h = hash_block(h);
			}
			key(ENG_T2, true); /* slot 2 reversed, slot 3 at half speed */
			tap(ENG_FWD);
			key(ENG_T2, false);
			run(4);
			bk_half(2);
			CHECK(E.slot[1].rev && E.slot[2].half);
			tap(ENG_PLAY); /* the loop: a bar */
			for (int b = 0; b < 2500; b++) {
				step();
				h = hash_block(h);
			}
			CHECK(E.loop_on && E.underruns == 0);
			bad += h != pin[mix][s + 3];
			same += s > -3 && h == pin[mix][s + 2];
			if (h != pin[mix][s + 3]) {
				printf("    PIN mix %d step %+d: 0x%08xu\n", mix, s, h);
			}
		}
	}
	CHECK(bad == 0 && same == 0);
	make_songs();
}

/* The wash's movers (set bytes 501-506). */
#define MV(shape, amt, target, per) (uint8_t)((shape) | (amt) << 3), (uint8_t)((target) | (per) << 3)

static void movers(const uint8_t *m)
{
	static uint8_t rec[512];

	memset(rec, 0, sizeof(rec));
	memcpy(rec, ENG_SET_MAGIC, 8);
	rec[164] = 1 + ENG_PAD_GRAIN;
	rec[172] = 2;
	memcpy(rec + 192, E.cfg.gmac, sizeof(E.cfg.gmac));
	memcpy(rec + 501, m, 2 * ENG_MOVERS);
	le32(rec + 508, eng_crc32(rec, 508));
	eng_lanes_set(&E, rec);
}

/* 300 blocks of a song with drums and bass dry, other and vocals washed: the movers m, the
 * wash up or down, the layer's fader dev (-1: none) up with it.
 */
static void mv_run(const uint8_t *m, bool up, int dev, int16_t (*o)[ENG_BLOCK * 2])
{
	bk_setup(2, true);
	movers(m);
	if (up) {
		fn_to(true);
		bk_fader(1, 255);
		if (dev >= 0) {
			bk_fader(dev, 255);
		}
		fn_to(false);
	}
	run(1500);
	for (int b = 0; b < 300; b++) {
		step();
		memcpy(o[b], out, sizeof(out));
	}
}

/* A level mover's value now, 0 .. 1, read back from washed slot 2's level offset. */
static float mv_seen(void)
{
	return -E.slot[2].lvol.tgt / (0.5f * E.mv[0].amt * E.slot[2].vol.v);
}

static void test_bake_movers(void)
{
	static int16_t dry[300][ENG_BLOCK * 2], got[300][ENG_BLOCK * 2];
	static const uint8_t none[6] = {0}, zero[6] = {MV(ENG_MV_SINE, 0, ENG_MT_LEVEL, 0), MV(ENG_MV_SAW, 0, ENG_MT_PAN, 5),
						       MV(ENG_MV_RANDOM, 0, ENG_MT_SPACE, 9)};
	static const uint8_t stems[6] = {MV(ENG_MV_SINE, 31, ENG_MT_LEVEL, 0), MV(ENG_MV_SAW, 31, ENG_MT_PAN, 3),
					 MV(ENG_MV_SQUARE, 31, ENG_MT_FILTER, 1)};
	static const int8_t dev_of[7] = {-1, -1, -1, -1, 0, 2, 3};

	bake_grp = 12;
	/* an amount of 0 is no mover: the wash as without */
	mv_run(none, true, -1, dry);
	CHECK(E.bk.cur == 2 && !E.mv[0].on && !E.mv[1].on && !E.mv[2].on);
	bk_done();
	mv_run(zero, true, -1, got);
	CHECK(!E.mv[0].on && !E.mv[1].on && !E.mv[2].on && E.nacks == 0 && !memcmp(dry, got, sizeof(dry)));
	bk_done();
	/* each target moves the wash, the washed stems only */
	for (int tg = ENG_MT_LEVEL; tg <= ENG_MT_RING; tg++) {
		uint8_t m[6] = {MV(ENG_MV_SINE, 31, tg, 0)};
		int d = dev_of[tg];

		if (d >= 0) { /* a device: up without the mover, and with the mover at its bottom */
			mv_run(m, true, -1, got);
			CHECK(!memcmp(dry, got, sizeof(dry)));
			bk_done();
			mv_run(none, true, d, dry);
			bk_done();
		}
		mv_run(m, true, d, got);
		CHECK(E.mv[0].on && E.nacks == 0 && E.underruns == 0 && bk_one_level() && memcmp(dry, got, sizeof(dry)));
		CHECK(E.slot[0].lvol.tgt == 0.0f && E.slot[1].lvol.tgt == 0.0f && E.slot[0].pan == 0.0f && E.slot[0].dj == 0.0f);
		bk_done();
		if (d >= 0) {
			mv_run(none, true, -1, dry);
			bk_done();
		}
	}
	/* the wash down: nothing moves */
	mv_run(none, false, -1, dry);
	bk_done();
	mv_run(stems, false, -1, got);
	CHECK(E.mv[0].on && E.mv[1].on && E.mv[2].on && E.bk.cur == 0);
	for (int n = 0; n < ENG_SLOTS; n++) {
		CHECK(E.slot[n].lvol.tgt == 0.0f && E.slot[n].pan == 0.0f && E.slot[n].dj == 0.0f);
	}
	/* ... and up, all three at once: a level move in and out ends on one level, nothing refused */
	fn_to(true);
	bk_fader(1, 255);
	run(1500);
	CHECK(E.bk.cur == 2 && bk_one_level() && E.slot[2].lvol.tgt < 0.0f && E.slot[3].pan != 0.0f);
	bk_fader(1, 0);
	run(1500);
	fn_to(false);
	CHECK(E.bk.cur == 0 && bk_one_level() && E.nacks == 0 && E.underruns == 0 && E.slot[2].lvol.tgt == 0.0f);
	bk_done();
	/* the shapes, over three cycles of 0.3 s: 0 .. 1, the square's edges and the random one's glide no steps */
	for (int sh = ENG_MV_SINE; sh <= ENG_MV_RANDOM; sh++) {
		uint8_t m[6] = {MV(sh, 31, ENG_MT_LEVEL, 0)};
		float lo = 1.0f, hi = 0.0f, was, jump = 0.0f;
		int ends = 0, falls = 0;

		mv_run(m, true, -1, got);
		was = mv_seen();
		for (int b = 0; b < 3 * 14400 / ENG_BLOCK; b++) {
			step();
			float v = mv_seen(), d = v > was ? v - was : was - v;

			lo = v < lo ? v : lo;
			hi = v > hi ? v : hi;
			ends += v < 0.001f || v > 0.999f;
			falls += was - v > 0.5f;
			jump = d > jump && d < 0.5f ? d : jump;
			was = v;
		}
		CHECK(lo >= 0.0f && hi <= 1.0f && jump < 0.2f && falls == (sh == ENG_MV_SAW ? 3 : 0));
		CHECK(sh == ENG_MV_RANDOM ? hi - lo > 0.05f : lo < 0.01f && hi > 0.99f);
		CHECK(sh != ENG_MV_SQUARE || ends > 2 * 14400 / ENG_BLOCK);
		bk_done();
	}
	/* free-running: a saw of 60 s stands where the block count has it after a level change and a stop and Play */
	{
		static const uint8_t m[6] = {MV(ENG_MV_SAW, 31, ENG_MT_LEVEL, 31)};

		mv_run(m, true, -1, got);
		CHECK(E.mv[0].inc > 0 && (uint64_t)E.mv[0].inc * (60u * ENG_RATE / ENG_BLOCK) / 4294967296.0 > 0.999 &&
		      (uint64_t)E.mv[0].inc * (60u * ENG_RATE / ENG_BLOCK) / 4294967296.0 < 1.001);
		for (int pass = 0; pass < 3; pass++) {
			if (pass == 1) {
				fn_to(true);
				bk_fader(1, 100);
				fn_to(false);
				run(1500);
				CHECK(E.bk.cur == 1);
			} else if (pass == 2) {
				fn_stop();
				run(200);
				tap(ENG_PLAY);
				run(600);
				CHECK(E.playing);
			}
			float want = (float)((uint32_t)((uint64_t)(E.blk - 1) * E.mv[0].inc) >> 8) * (1.0f / 16777216.0f);

			CHECK(bk_at(2) > 0 && mv_seen() > want - 0.0001f && mv_seen() < want + 0.0001f);
		}
		bk_done();
	}
	/* no room: the mover is refused, shown once, and the wash plays as without; a filter mover leaves no filter on */
	for (int pass = 0; pass < 2; pass++) {
		uint8_t m[6] = {MV(ENG_MV_SINE, 31, pass ? ENG_MT_FILTER : ENG_MT_LEVEL, 0)};

		mv_run(none, true, -1, dry);
		bk_done();
		bk_setup(2, true);
		E.cfg.cost[pass ? ENG_CY_FILTER : ENG_CY_LANE] = 2000;
		movers(m);
		CHECK(!E.mv[0].on && E.nacks == 1 && E.nk.why == ENG_NK_CPU);
		for (int n = 0; n < ENG_SLOTS; n++) {
			CHECK(!(E.fx[ENG_FX_F1 + n].on && E.fx[ENG_FX_F1 + n].tgt == n));
		}
		fn_to(true);
		bk_fader(1, 255);
		fn_to(false);
		run(1500);
		for (int b = 0; b < 300; b++) {
			step();
			memcpy(got[b], out, sizeof(out));
		}
		CHECK(!memcmp(dry, got, sizeof(dry)) && E.nacks == 1);
		bk_done();
	}
	bake_grp = 3;
}

/* What the movers may do and cost. Three on one device (each as deep as it goes): the device is
 * moved down from the amount the hand set and back, never above it. Three on the stems (level,
 * pan, filter) with the wash down: the model of a set with none, and no DJ filter on; with the
 * wash up: their cycles and a DJ filter on each washed stem's slot, in the model; down again: gone.
 */
static void test_bake_mover_cost(void)
{
	static const uint8_t none[6] = {0};
	static const uint8_t dev[6] = {MV(ENG_MV_SINE, 31, ENG_MT_SPACE, 0), MV(ENG_MV_SAW, 31, ENG_MT_SPACE, 2),
				       MV(ENG_MV_RANDOM, 31, ENG_MT_SPACE, 1)};
	static const uint8_t stems[6] = {MV(ENG_MV_SINE, 31, ENG_MT_LEVEL, 0), MV(ENG_MV_SINE, 31, ENG_MT_PAN, 2),
					 MV(ENG_MV_SINE, 31, ENG_MT_FILTER, 1)};
	float lo = 0.0f, hi = -9.0f;
	int model[2][3];

	bake_grp = 12;
	bk_setup(2, true);
	movers(dev);
	fn_to(true);
	bk_fader(1, 255);
	bk_fader(0, 255);
	fn_to(false);
	run(1500);
	for (int b = 0; b < 6000; b++) {
		step();
		float v = drift_off(ENG_FX_VERB, 8) / E.fx[ENG_FX_VERB].k[8];

		lo = v < lo ? v : lo;
		hi = v > hi ? v : hi;
	}
	CHECK(E.gr.von && hi <= 0.0f && hi > -0.3f && lo < -1.5f && E.nacks == 0);
	bk_done();
	for (int k = 0; k < 2; k++) {
		bk_setup(2, true);
		movers(k ? stems : none);
		CHECK(E.mv[2].on == (k == 1) && E.nacks == 0);
		for (int w = 0; w < 3; w++) { /* the wash down, up, down again */
			fn_to(true);
			bk_fader(1, w == 1 ? 255 : 0);
			fn_to(false);
			run(1500);
			model[k][w] = bk_model();
			for (int n = 0; n < ENG_SLOTS; n++) {
				bool on = E.fx[ENG_FX_F1 + n].on && E.fx[ENG_FX_F1 + n].tgt == n;

				CHECK(on == (k == 1 && w == 1 && n >= 2));
			}
		}
		bk_done();
	}
	CHECK(model[1][0] == model[0][0] && model[1][2] == model[0][2] && model[1][1] > model[0][1] &&
	      model[1][1] <= ENG_CPU_FRAME * 85 / 100);
	printf("  the stems' movers (level, pan, filter): the model %d with the wash down (none: %d), %d with it up (none: %d)\n",
	       model[1][0], model[0][0], model[1][1], model[0][1]);
	/* a DJ filter the mover holds, asked for from outside meanwhile (a lane's or a hand's latch of
	 * one that is on makes it theirs: eng_inst.by, set here as latch() does): not let go with the
	 * wash down; the mover's own is
	 */
	bk_setup(2, true);
	movers(stems);
	fn_to(true);
	bk_fader(1, 255);
	fn_to(false);
	run(1500);
	CHECK(E.fx[ENG_FX_F1 + 2].on && E.fx[ENG_FX_F1 + 3].on && E.mv_dj == 12);
	E.fx[ENG_FX_F1 + 2].by = -1;
	fn_to(true);
	bk_fader(1, 0);
	fn_to(false);
	run(1500);
	CHECK(E.fx[ENG_FX_F1 + 2].on && E.fx[ENG_FX_F1 + 2].tgt == 2 && !E.fx[ENG_FX_F1 + 3].on && E.mv_dj == 0);
	bk_done();
	bake_grp = 3;
}

/* A filter mover in a tight state (the owner's song a step down, space, color and the wash's
 * first level up, the ring on and out, a stem cut, the ring's fader moved): its DJ filters are
 * taken only with the ring at its full rung and nothing waiting for room. (The ring's ask took
 * the mover's filter back, the mover took it again when its fade was over, and so on: the ladder
 * stepping some 45 times a second with the bank off, and the model over the cap for good once
 * the wash went to its top.)
 */
static void test_bake_mover_room(void)
{
	static const uint8_t one[6] = {MV(ENG_MV_SINE, 31, ENG_MT_FILTER, 0)};
	int steps = 0, over = 0, shed = 0, held = 0, lad;

	bk_owner();
	movers(one);
	speed_taps(ENG_RWD, 1);
	fn_to(true);
	bk_fader(0, 255);
	run(300);
	bk_fader(2, 255);
	run(300);
	bk_fader(1, 46);
	run(1000);
	bk_fader(3, 255);
	run(1500);
	fn_to(false);
	tap(ENG_T1);
	run(400);
	fn_to(true);
	no_thaw();
	fader(3, 600);
	lad = E.gr.lad;
	for (int b = 0; b < 2000; b++) {
		step();
		steps += E.gr.lad != lad;
		lad = E.gr.lad;
	}
	fader(1, 1023);
	for (int b = 0; b < 5000; b++) {
		step();
		over += bk_model() > ENG_CPU_FRAME * 85 / 100;
	}
	CHECK(steps < 10 && over == 0 && E.bk.cur == 4);
	fn_to(false);
	bk_done();
	/* the ring down its ladder: no filter is taken into the room it is to come back to; the
	 * ring back at its full rung (the song at x 1): one a washed slot
	 */
	for (int dev = 0; dev < 4; dev++) {
		bk_owner();
		movers(one);
		speed_taps(ENG_RWD, 1);
		fn_to(true);
		bk_fader(3, 255);
		run(300);
		if (dev & 1) {
			bk_fader(0, 255);
			run(300);
		}
		if (dev & 2) {
			bk_fader(2, 255);
			run(300);
		}
		bk_fader(1, 255);
		for (int b = 0; b < 3000; b++) {
			step();
			held += E.gr.bon && E.gr.lad && E.mv_dj;
		}
		shed += E.gr.lad != 0;
		fn_to(false);
		speed_taps(ENG_FWD, 1);
		run(1500);
		CHECK(E.spd_i == 0 && E.gr.lad == 0 && E.mv_dj == 12 && bk_model() <= ENG_CPU_FRAME * 85 / 100);
		bk_done();
	}
	CHECK(shed > 0 && held == 0);
	bake_grp = 3;
}

/* A pan mover's pan is in the model the wash is asked with: the washed slots count as panned
 * from the ask on. (The pan came with the mover's first block on the wash, after the admission:
 * a wash that just fit was over the cap by the slots' pan for good.) Swept over the room left.
 */
static void test_bake_mover_pan(void)
{
	static const uint8_t pan[6] = {MV(ENG_MV_SINE, 31, ENG_MT_PAN, 3)};
	int tight = 0, open = 0;

	for (int more = 470; more < 500; more++) { /* (the wash down stays under the cap) */
		int over = 0;

		bk_owner();
		movers(pan);
		E.cfg.cost[ENG_CY_LIMIT] += (uint16_t)more;
		fn_to(true);
		bk_fader(1, 255);
		for (int b = 0; b < 2500; b++) {
			step();
			over += bk_model() > ENG_CPU_FRAME * 85 / 100;
		}
		tight += E.bk.cur == 4 && bk_model() > ENG_CPU_FRAME * 85 / 100 - 2 * ENG_PAN_CY;
		open += E.bk.cur == 0;
		CHECK(over == 0);
		fn_to(false);
		bk_done();
	}
	CHECK(tight > 0 && open > 0); /* (the sweep crosses the last wash that fits) */
	bake_grp = 3;
}

/* A wash wanted while stopped is what Play starts on: the washed stems' voices go to their bakes
 * where they stand, with no second voice, no crossfade and nothing asked of the player at Play.
 * Before the first Play: drums and bass cut, Function + fader 2 to the top, Play: the two washed
 * stems on their top bakes from the first block, no nack. The same after a stop inside the song:
 * what Play brings is, sample for sample, what a run that took the wash up by a move while playing
 * and stopped at the same block brings. Function + fwd held (the entry) while stopped: its level
 * at once. A card rate with no room for the level's reads: refused, one nack, the start dry.
 */
static void test_bake_start(void)
{
	static int16_t up[300][ENG_BLOCK * 2];
	int same = 0, loud = 0;

	bake_grp = 12; /* other and vocals washed */
	for (int pass = 0; pass < 2; pass++) { /* 0: the wash up while playing; 1: while stopped */
		bk_setup(2, true);
		tap(ENG_T1);
		tap(ENG_T2);
		if (!pass) {
			fn_to(true);
			bk_fader(1, 255);
			fn_to(false);
		}
		run_to(96000);
		CHECK(E.bk.cur == (pass ? 0 : 2) && E.slot[0].cut && E.slot[1].cut);
		fn_stop();
		CHECK(!E.playing);
		fn_to(true);
		bk_fader(1, 255);
		fn_to(false);
		run(300);
		CHECK(E.bk.cur == 2 && !E.bk.st && bk_at(2) == 2 && bk_at(3) == 2 && bk_at(0) == 0 && voices_used() == 4);
		CHECK(E.nacks == 0 && E.underruns == 0);
		key(ENG_PLAY, true);
		for (int b = 0; b < 300; b++) {
			step();
			if (b == 2) {
				key(ENG_PLAY, false);
			}
			if (!pass) {
				memcpy(up[b], out, sizeof(out));
			} else {
				same += !memcmp(up[b], out, sizeof(out));
			}
			loud += b == 0 && (out[50] || out[51] || out[100]);
		}
		CHECK(E.playing && E.nacks == 0 && E.underruns == 0 && bk_one_level());
		bk_done();
	}
	CHECK(same == 300 && loud == 2);
	/* Play in the block after the fader's last step (no rest): the level the fader has, no second
	 * voice, no crossfade; the washed stems sound when their bakes are read
	 */
	bk_setup(2, true);
	run_to(96000);
	fn_stop();
	fn_to(true);
	for (int v = 15; v <= 255; v += 40) {
		bk_fader(1, v);
	}
	fn_to(false);
	key(ENG_PLAY, true);
	int late = -1, vmax = 0;

	for (int b = 0; b < 300; b++) {
		step();
		if (b == 2) {
			key(ENG_PLAY, false);
		}
		CHECK(b || (E.playing && E.bk.cur == 2 && bk_at(2) == 2 && bk_at(3) == 2 && (out[50] || out[51] || out[100])));
		late = late < 0 && !E.voice[E.slot[2].va].under && !E.voice[E.slot[3].va].under ? b : late;
		vmax = voices_used() > vmax ? voices_used() : vmax;
	}
	CHECK(late >= 0 && late < 15 && vmax == 4 && !E.bk.st && E.nacks == 0 && bk_one_level());
	printf("  baked wash: Play in the block after the fader: on its level from the first block, the washed stems heard %d ms on\n", 2 * late);
	bk_done();
	/* before the first Play, by the fader and by the entry */
	for (int pass = 0; pass < 2; pass++) {
		lofi_half = true;
		bake_songs(2);
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		faders(1023, 1023, 1023, 1023);
		run(300);
		tap(ENG_T1);
		tap(ENG_T2);
		fn_to(true);
		if (pass) {
			key(ENG_FWD, true);
			run(260);
			key(ENG_FWD, false);
			step();
		} else {
			bk_fader(1, 255);
		}
		run(100);
		CHECK(!E.playing && E.bk.cur == 2 && bk_at(2) == 2 && bk_at(3) == 2 && E.led[1] == 1023);
		fn_to(false);
		run(200);
		int model = eng_fx_cycles(&E);

		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		CHECK(E.playing && (out[50] || out[51] || out[100]) && eng_fx_cycles(&E) == model);
		run(500);
		CHECK(E.nacks == 0 && E.underruns == 0 && E.bk.cur == 2 && !E.bk.st && bk_one_level() && voices_used() == 4);
		bk_done();
	}
	/* a card with no room for the read rate refuses the level (here one too slow for the stems
	 * themselves: this image's bakes read what its stems do): one nack, the start dry. The devices
	 * and a scene set while stopped are on before Play.
	 */
	lofi_half = true;
	bake_songs(2);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	E.capacity = 250; /* 150 blocks a second: 4 lo-fi voices read 190 */
	faders(1023, 1023, 1023, 1023);
	run(300);
	fn_to(true);
	bk_fader(1, 255);
	run(100);
	CHECK(E.nacks == 1 && E.nk.why == ENG_NK_READ && E.bk.cur == 0 && E.bk.want == 0 && bk_at(2) == 0 && bk_at(3) == 0);
	bk_fader(0, 255);
	tap(ENG_T1);
	run(150); /* (the amount goes to its second scene's: the top) */
	CHECK(E.gr.von && E.bk.sc & 1u && E.bk.v[0] == 255);
	fn_to(false);
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	CHECK(E.playing && (out[50] || out[51] || out[100]) && E.gr.von && E.fx[ENG_FX_VERB].on);
	run(500);
	CHECK(E.nacks == 1 && E.underruns == 0 && E.bk.cur == 0 && !E.bk.st && bk_one_level() && voices_used() == 4);
	E.capacity = 900; /* room: the level is taken where the song stands */
	fn_stop();
	fn_to(true);
	bk_fader(1, 0);
	bk_fader(1, 255);
	run(100);
	CHECK(E.nacks == 1 && E.bk.cur == 2 && bk_at(2) == 2 && bk_at(3) == 2);
	fn_to(false);
	bk_done();
	printf("  baked wash: a level wanted while stopped is what Play starts on: %d of 300 blocks the samples of the wash taken up while playing\n", same);
	bake_grp = 3;
}

/* A washed stem's bake is read where its stem would be: the voice's place is the stem's own (a
 * bake changes the track, not the place). Pinned elsewhere: level moves, the start after a stop,
 * song changes, mix-ins, scenes, a jam's replay. Here the master loop's wraps and the reset: block
 * for block the washed voices stand where a dry stem's does.
 */
static void test_bake_place(void)
{
	int same = 0, wraps = 0;
	int64_t last = 0;

	bk_setup(2, true);
	fn_to(true);
	bk_fader(1, 255);
	fn_to(false);
	run(700);
	CHECK(bk_all(2));
	tap(ENG_PLAY);
	for (int b = 0; b < 1500; b++) {
		const struct eng_voice *w0 = &E.voice[E.slot[0].va], *w1 = &E.voice[E.slot[1].va], *d = &E.voice[E.slot[3].va];

		step();
		same += w0->bk == 2 && w1->bk == 2 && !d->bk && w0->ipos == d->ipos && w1->ipos == d->ipos;
		wraps += d->ipos < last;
		last = d->ipos;
	}
	CHECK(E.loop_on && wraps >= 3 && same == 1500);
	tap(ENG_PLAY);
	run(300);
	CHECK(!E.loop_on && bk_all(2));
	play_triple();
	run(600);
	CHECK(bk_all(2) && E.nacks == 0 && E.underruns == 0);
	bk_done();
	printf("  baked wash: through %d wraps of the master loop the washed voices stand where a dry stem's does\n", wraps);
}

/* Back from the wash's layer a slot's volume does not jump to its fader (left where the layer had
 * it): it holds until the fader's first deliberate move (20 of 1023 for 7 blocks: not a spike,
 * not the fader's noise), then moves with the hand by the part of the travel left that way, never
 * against it and never by a jump, and is the fader again once the two meet. The fader left low
 * and pushed up does not pull the volume down (it glided to the fader: 1.00 fell to 0.39).
 */
static float catch_walk(int from, int to, float *worst, int *against)
{
	float was = E.slot[1].vol.v;

	for (int b = 0; b <= 60; b++) {
		fader(1, from + (to - from) * (b < 40 ? b : 40) / 40);
		step();
		float d = E.slot[1].vol.v - was;

		*worst = fabsf(d) > *worst ? fabsf(d) : *worst;
		*against += d != d || (to > from ? d < -1e-6f : d > 1e-6f); /* (or not a number) */
		was = E.slot[1].vol.v;
	}
	return was;
}

static void test_bake_catch(void)
{
	float worst = 0.0f, v0 = 500.0f / 1023.0f, v;
	int against = 0;
	uint32_t lcg = 7;

	bk_setup(2, true);
	faders(1023, 500, 1023, 1023);
	run(100);
	CHECK(fabsf(E.slot[1].vol.tgt - v0) < 0.002f);
	fn_to(true);
	bk_fader(1, 255);
	fn_to(false);
	run(700);
	CHECK(E.bk.cur == 2 && E.slot[1].wait && fabsf(E.slot[1].vol.v - v0) < 0.002f);
	fader(1, 990); /* a spike of one scan, then 4 s of the fader's noise (+-8): not a move */
	run(1);
	fader(1, 1020);
	run(300);
	for (int b = 0; b < 2000; b++) {
		lcg = lcg * 1664525u + 1013904223u;
		fader(1, 1012 - 8 + (int)(lcg >> 16) % 17);
		run(1);
	}
	CHECK(E.slot[1].wait && E.slot[1].vol.v == E.slot[1].vol.tgt && fabsf(E.slot[1].vol.v - v0) < 0.002f);
	v = catch_walk(1012, 506, &worst, &against); /* down half the way: half the volume */
	CHECK(!E.slot[1].wait && fabsf(v - v0 / 2.0f) < 0.01f && !against && worst < 0.03f); /* (0.024: the 3 blocks' travel that made it a move) */
	v = catch_walk(506, 1000, &worst, &against); /* back up from there: by the travel left to the top, to full */
	CHECK(fabsf(v - (v0 / 2.0f + (1.0f - v0 / 2.0f) * 494.0f / 517.0f)) < 0.02f && !against && worst < 0.03f);
	v = catch_walk(1000, 1023, &worst, &against); /* the top: the two meet (the travel left there is short and steep) */
	CHECK(fabsf(v - 1.0f) < 0.002f && !E.slot[1].scale && !against);
	fader(1, 900); /* the fader is followed as ever */
	run(3);
	CHECK(fabsf(E.slot[1].vol.v - 900.0f / 1023.0f) < 0.002f && E.bk.cur == 2 && E.nacks == 0);
	bk_done();
	/* the volume full, the fader left at 200 by the layer and pushed up 200: it stays full */
	bk_setup(2, true);
	faders(1023, 1023, 1023, 1023);
	run(100);
	fn_to(true);
	bk_fader(1, 50);
	fn_to(false);
	run(700);
	CHECK(E.slot[1].wait && E.slot[1].vol.v == 1.0f);
	worst = 0.0f;
	v = catch_walk(200, 400, &worst, &against);
	CHECK(!E.slot[1].wait && v == 1.0f && !against);
	v = catch_walk(400, 100, &worst, &against); /* down from where the hand turned: a quarter of that travel left, a quarter of the volume */
	CHECK(fabsf(v - 0.25f) < 0.03f && !against && worst < 0.045f); /* (300 counts in 80 ms) */
	v = catch_walk(100, 0, &worst, &against); /* the bottom: the two meet */
	CHECK(v == 0.0f && !E.slot[1].scale && !against);
	fader(1, 300);
	run(3);
	CHECK(fabsf(E.slot[1].vol.v - 300.0f / 1023.0f) < 0.002f && E.nacks == 0);
	bk_done();
	printf("  baked wash: back in the home layer the volume moves with the hand, %.4f a block at most\n", worst);
}

/* The same at the fader's ends: every move scales from where the fader and the volume are now, so
 * there is travel to scale over wherever the hand turns (scaled from the place the layer left, a
 * fader left at the bottom and pushed up had none on the way back: the volume stayed full down to
 * the bottom and was cut there in a block; left at the top with the volume down and pulled, it
 * stayed down with the fader back at the top). The fader left at `left` with the volume `vol`,
 * moved `by` and back to its end, read on there for 200 ms: the volume goes all the way with the
 * hand, never against it, 3 % a block at most, and is at the end's when the fader is; then the
 * fader's noise at rest in the middle (+-19 for 4 s) moves nothing.
 */
static void catch_end(int vol, int left, int by)
{
	float worst = 0.0f, v, mid;
	int against = 0, end = by > 0 ? 0 : 1023;
	uint32_t lcg = 3;

	bk_setup(2, true);
	faders(1023, vol, 1023, 1023);
	run(100);
	fn_to(true);
	bk_fader(1, left / 4);
	fn_to(false);
	run(700);
	CHECK(E.slot[1].wait && fabsf(E.slot[1].vol.v - (float)vol / 1023.0f) < 0.002f);
	v = catch_walk(left, left + by, &worst, &against);
	CHECK(!E.slot[1].wait && !against);
	mid = catch_walk(left + by, left + by / 2, &worst, &against); /* half the way back: well on its way with the hand */
	CHECK(abs(by) < 150 || (by > 0 ? mid < v - 0.2f * v : mid > v + 0.2f * (1.0f - v))); /* (a move inside the noise is none) */
	CHECK(!against);
	v = catch_walk(left + by / 2, end, &worst, &against);
	for (int b = 0; b < 100; b++) { /* read on at its end, as the scan does */
		float was = E.slot[1].vol.v;

		fader(1, end);
		step();
		worst = fabsf(E.slot[1].vol.v - was) > worst ? fabsf(E.slot[1].vol.v - was) : worst;
	}
	CHECK(E.slot[1].vol.v == (float)end / 1023.0f && !E.slot[1].scale && !against && worst <= 0.0301f);
	(void)catch_walk(end, 500, &worst, &against); /* the plain fader; and back in the layer and out, its noise at rest */
	fn_to(true);
	bk_fader(1, 60);
	fn_to(false);
	run(700);
	(void)catch_walk(240, 400, &worst, &against);
	v = E.slot[1].vol.tgt;
	for (int b = 0; b < 2000; b++) { /* (its first readings take up the slack behind the hand: FAD_NOISE of travel at most, once) */
		lcg = lcg * 1664525u + 1013904223u;
		fader(1, 400 - 19 + (int)(lcg >> 16) % 39);
		run(1);
		mid = b == 500 ? E.slot[1].vol.v : mid;
	}
	CHECK(E.slot[1].scale && E.slot[1].vol.v == mid && fabsf(mid - v) < 0.02f && E.nacks == 0);
	bk_done();
}

static void test_bake_catch_ends(void)
{
	static const int16_t c[][3] = {
		{1023, 0, 150}, {1023, 0, 700}, {500, 0, 30}, {1023, 5, 300}, {1023, 40, 300}, {1023, 80, 300},
		{0, 1023, -150}, {0, 1023, -30}, {0, 1023, -700}, {500, 1023, -60}, {0, 1018, -300}, {0, 943, -300},
		{0, 1023, -36}, {1023, 0, 36},
	};

	for (unsigned k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
		catch_end(c[k][0], c[k][1], c[k][2]);
	}
	/* the fader left 10 counts above the bottom with the volume full, its noise 0 to 20 for 4 s
	 * (stray readings of the end among them): no move, the volume waits; pushed up 50 and let back
	 * to rest there (the volume near the bottom with it), noise again: the end's readings cut
	 * nothing, 3 % a block at most
	 */
	float worst = 0.0f, was;
	int against = 0;
	uint32_t lcg = 5;

	bk_setup(2, true);
	faders(1023, 1023, 1023, 1023);
	run(100);
	fn_to(true);
	bk_fader(1, 2);
	fader(1, 10);
	fn_to(false);
	run(700);
	for (int b = 0; b < 2000; b++) {
		lcg = lcg * 1664525u + 1013904223u;
		fader(1, (int)(lcg >> 16) % 21);
		run(1);
	}
	CHECK(E.slot[1].wait && E.slot[1].vol.v == 1.0f);
	(void)catch_walk(10, 60, &worst, &against);
	CHECK(!E.slot[1].wait && E.slot[1].vol.v == 1.0f);
	worst = 0.0f;
	for (int b = 0; b < 2000; b++) {
		lcg = lcg * 1664525u + 1013904223u;
		was = E.slot[1].vol.v;
		fader(1, b < 25 ? 60 - 2 * b : (int)(lcg >> 16) % 21);
		step();
		worst = fabsf(E.slot[1].vol.v - was) > worst ? fabsf(E.slot[1].vol.v - was) : worst;
	}
	CHECK(E.slot[1].vol.v <= 20.0f / 1023.0f && worst <= 0.0301f && E.nacks == 0);
	bk_done();
}

/* A washed stem's bake goes where its stem goes: its slot's chain, pan and send. A slot panned
 * left plays its bake as it would the stem the track was made of, sample for sample; a wah on
 * the slot is heard on the bake. With something on the wash's bus (the layer's color and space on
 * the wash only) the slot's output goes there by the share of it that reads a bake: over a move
 * from the stem that share rises with the crossfade, the duck's key on the slot or not. A roll
 * begun inside a stem's move takes every slot to the next song at the wash's level.
 */
static void test_bake_route(void)
{
	static int16_t want[50][ENG_BLOCK * 2];
	int same = 0, pl = 0, pr = 0;
	uint32_t h[2] = {0, 0};

	bk_setup(3, false);
	faders(0, 0, 0, 1023);
	run(100);
	E.tl[0].song.stem[3].pan = -31; /* (the song's pan of the stem) */
	run_to(200000);
	for (int i = 0; i < 50; i++) {
		step();
		memcpy(want[i], out, sizeof(out));
		for (int k = 0; k < ENG_BLOCK; k++) {
			pl = abs(out[2 * k]) > pl ? abs(out[2 * k]) : pl;
			pr = abs(out[2 * k + 1]) > pr ? abs(out[2 * k + 1]) : pr;
		}
	}
	CHECK(pl > 100 && pr == 0);
	for (int f = 0; f < 2; f++) {
		bk_setup(3, true);
		faders(1023, 0, 0, 0);
		run(10);
		key(ENG_FN, true);
		step();
		bk_fader(1, 170);
		run(600);
		CHECK(E.bk.cur == 2 && bk_at(0) == 2);
		if (f) {
			CHECK(eng_fx_latch(&E, ENG_FX_WAH, 0));
		}
		E.tl[0].song.stem[0].pan = -31;
		run_to(200000);
		for (int i = 0; i < 50; i++) {
			step();
			same += !f && !memcmp(want[i], out, sizeof(out));
			h[f] = eng_crc32((const uint8_t *)out, sizeof(out)) ^ (h[f] << 1 | h[f] >> 31);
		}
		CHECK(same == 50 && E.fx[ENG_FX_WAH].tgt == (f ? 0 : -1) && E.underruns == 0 && E.nacks == 0);
	}
	CHECK(h[0] != h[1]); /* the slot's wah is on its bake */
	/* the bus: the slot's share on it follows the crossfade */
	for (int dk = 0; dk < 2; dk++) {
		int up = 0;
		float w = 0.0f, big = 0.0f;
		bool mono = true;

		bk_setup(3, true);
		E.cfg.w_grp = true;
		key(ENG_FN, true);
		step();
		bk_fader(2, 255);
		bk_fader(0, 255);
		if (dk) {
			CHECK(eng_fx_latch(&E, ENG_FX_DUCK, ENG_TGT_MASTER));
			eng_fx_knob(&E, ENG_FX_DUCK, 2, 0);
			eng_fx_knob(&E, ENG_FX_DUCK, 3, 0);
		}
		run(100);
		CHECK(E.gr.con && E.gr.von && E.dkey == (dk ? 0 : -1) && E.bk.bw[0] == 0.0f && !(E.fxs & 1u));
		bk_fader(1, 170);
		for (int b = 0; b < 600; b++) {
			step();
			mono = mono && E.bk.bw[0] >= w;
			big = E.bk.bw[0] - w > big ? E.bk.bw[0] - w : big;
			up += E.bk.bw[0] > w;
			w = E.bk.bw[0];
			CHECK(w == 0.0f || E.fxs & 1u || E.bk.dir & 1u);
		}
		CHECK(mono && up > 20 && big < 0.05f && w == 1.0f && E.bk.bw[1] == 1.0f && E.bk.bw[2] == 0.0f);
		CHECK(E.bk.cur == 2 && E.underruns == 0 && E.nacks == 0);
		if (dk) {
			printf("  baked wash: a slot's share on the wash's bus rises with its crossfade (%d blocks, %.3f a block at most), the duck's key on it or not\n",
			       up, (double)big);
		}
	}
	/* a roll begun inside a stem's move */
	bk_setup(3, true);
	cue_next(1);
	int j = E.cue;

	key(ENG_FN, true);
	step();
	bk_fader(1, 170);
	for (int b = 0; b < 200 && !(E.slot[0].vb >= 0 && E.slot[0].x.v > 0.1f); b++) {
		step();
	}
	CHECK(E.slot[0].vb >= 0 && E.voice[E.slot[0].vb].bk == 2 && E.slot[0].x.v < 0.9f);
	key(ENG_FN, false);
	step();
	key(ENG_FWD, true);
	step();
	CHECK(E.slot[0].vb >= 0 && E.slot[0].x.v < 1.0f && E.bk.st);
	for (int b = 0; b < 12000 && E.lead != j; b++) {
		step();
	}
	CHECK(E.lead == j);
	run(2500);
	key(ENG_FWD, false);
	run(600);
	CHECK(E.bk.tl == j && E.bk.cur == 2 && !E.bk.st && bk_all(2) && bk_voices() == 4);
	for (int n = 0; n < 4; n++) {
		CHECK(E.voice[E.slot[n].va].tl == j);
	}
	CHECK(E.underruns == 0 && E.nacks == 0);
	printf("  baked wash: a washed stem's bake through its slot's pan and wah; a roll begun inside a stem's move ends on the next song at the level\n");
	bk_done();
}

/* The CPU model with the wash up, ring, color and space on it: at rest what the song costs dry
 * with the same devices (4 voices) and the ring, which rests while the song is dry; in a move one
 * crossfading slot more; inside the budget, and no refusal.
 */
static void test_bake_model(void)
{
	for (int grp = 3; grp <= 15; grp += 12) {
		int fx0, b0, fx, b, bmin, vmax = 0;

		bake_grp = grp;
		bk_setup(2, true);
		key(ENG_FN, true);
		step();
		bk_fader(0, 255);
		bk_fader(2, 255);
		bk_fader(3, 255);
		run(300);
		fx0 = eng_fx_cycles(&E);
		bmin = b0 = eng_fx_budget(&E);
		bk_fader(1, 255);
		for (int k = 0; k < 900; k++) {
			step();
			bmin = eng_fx_budget(&E) < bmin ? eng_fx_budget(&E) : bmin;
			vmax = bk_voices() > vmax ? bk_voices() : vmax;
			CHECK(eng_fx_cycles(&E) <= eng_fx_budget(&E));
		}
		fx = eng_fx_cycles(&E);
		b = eng_fx_budget(&E);
		CHECK(E.bk.cur == 2 && !E.bk.st && bk_voices() == 4 && vmax == 5 && fx == fx0 + ENG_BANK_CY && b == b0 && bmin < b &&
		      E.nacks == 0 && E.underruns == 0);
		printf("  baked wash model, %d washed stems, ring + color + space up (24 kHz): the devices %d of a budget of %d at rest (dry, the ring resting: %d of %d), of %d in a move (a crossfading slot: %d); %d voices at most\n",
		       __builtin_popcount((unsigned)grp), fx, b, fx0, b0, bmin, b - bmin, vmax);
		key(ENG_FN, false);
		run(5);
		bk_done();
	}
	bake_grp = 3;
}

static int max_step(int16_t *last);
#define SWAP_STEP 600

/* A scene swap with the fader up, each device, there and back: no click. The largest step between
 * two samples in the half second after each swap against the same passage without one (the
 * music's own largest, x 1.5 + 600, as the brake's seams); and what the swap adds to that
 * passage in the first swap's first 4 blocks (the two runs' difference, sample by sample: the amount has
 * moved 8 of 255 by then) steps by next to nothing. And a set's devices: the first record
 * (bytes 178-184, 479-487, 497) is the device in both scenes; a second one, as a set made before
 * carried it, is not read.
 */
static void test_bake_scene_seam(void)
{
	static const int tk[3] = {ENG_T1, ENG_T3, ENG_T4};
	uint8_t set[512] = {0};
	static int16_t plain[500 * 2 * ENG_BLOCK];
	int worst = 0, music = 0, added = 0;

	set[173] = 1;
	memcpy(set + 178, (uint8_t[]){128, 230, 160, 255, 200, 60, 100}, 7);
	memcpy(set + 479, (uint8_t[]){200, 0, 140, 128, 150, 128, 128, 128, 255}, 9);
	set[497] = 45;
	memset(set + 185, 9, 7); /* (a second scene of before) */
	memset(set + 488, 9, 9);
	set[499] = 9;
	for (int k = 0; k < 3; k++) {
		int m[2] = {0, 0};

		for (int sw = 0; sw < 2; sw++) {
			int16_t last[2] = {0, 0};
			int dl[2] = {0, 0};

			bk_setup(3, true);
			eng_wash_cfg(&E.cfg, set);
			key(ENG_FN, true);
			step();
			for (int n = 0; n < 4; n++) {
				bk_fader(n, 255);
			}
			run(700);
			CHECK(E.bk.cur == 3 && E.bk.v[tk[k]] == 127 && E.gr.von && E.gr.con && E.gr.bon);
			(void)max_step(last);
			for (int b = 0; b < 500; b++) {
				if (sw && b % 250 == 0) {
					key(tk[k], true);
				} else if (sw && b % 250 == 5) {
					key(tk[k], false);
				}
				step();
				int d = max_step(last);

				m[sw] = d > m[sw] ? d : m[sw];
				for (int i = 0, c = 0; i < 2 * ENG_BLOCK; i++, c ^= 1) {
					int16_t *r = plain + b * 2 * ENG_BLOCK + i;
					int x = out[i] - *r;

					if (!sw) {
						*r = out[i];
					} else {
						added = b < 4 && abs(x - dl[c]) > added ? abs(x - dl[c]) : added;
						dl[c] = x;
					}
				}
				CHECK(!sw || b != 249 || (E.bk.v[tk[k]] == 255 && E.bk.sc == 1u << tk[k]));
			}
			CHECK(!sw || (E.bk.v[tk[k]] == 127 && !E.bk.sc));
			/* the one record, whichever scene: the ring's decay, the color's noise by its amount, the space's decay */
			CHECK(E.gr.p[ENG_GP_BANK + ENG_BK_DECAY] == 230 && E.bk.cn == (127 * 45 + 127) / 255 && E.gr.p[ENG_GP_VERB + 1] == 150);
			key(ENG_FN, false);
			bk_done();
		}
		CHECK(m[0] > 0 && m[1] <= m[0] * 3 / 2 + 600);
		worst = m[1] > worst ? m[1] : worst;
		music = m[0] > music ? m[0] : music;
	}
	CHECK(added <= SWAP_STEP);
	printf("  a scene swap with the fader up (space, color, ring; there and back): the largest step %d, the passage's own %d; what the swap adds in its first 4 blocks steps by %d at most\n", worst, music, added);
}

/* The layer's devices: fader 1 space, 3 color, 4 ring, each an amount of its one set of settings.
 * A device's two scenes are the two halves of that range: the first from nothing to half over the
 * fader's travel, the second nothing at the fader's bottom and from just above half to all of it;
 * the Track key under the fader swaps them at the press (a tap stays, a hold is momentary), the
 * amount going to the other half's 2 of 255 a block, the settings the same. Track 2: a tap
 * the bar-loop hold (the bakes loop with the song), held 2 s the lift armed, fired by the Function
 * release: every device at its bottom and in its first scene, the stems dry again, the loop let
 * go. The brake (Function + rwd held) lifts too: the devices at once, the bakes brake as stems do
 * and the stems are dry again after the tape start.
 */
static void test_bake_layer(void)
{
	const uint8_t *gp;

	bk_setup(3, true);
	gp = E.gr.p;
	E.cfg.snap_on = ENG_SNAP_OFF;
	key(ENG_FN, true);
	step();
	bk_fader(0, 255);
	bk_fader(2, 255);
	bk_fader(3, 255);
	run(130); /* (the amounts glide to the faders) */
	CHECK(E.gr.von && E.fx[ENG_FX_VERB].tgt == ENG_TGT_MASTER && E.gr.con && E.fx[ENG_FX_COLOR].tgt == ENG_TGT_MASTER && E.gr.bon);
	CHECK(E.fx[ENG_FX_COLOR].k[4] == 0.0f); /* no noise in the default color */
	/* the first scene at the fader's top: half of the device (the space's wet 160, the color's drive 120, the ring's wet 180) */
	CHECK(!E.bk.sc && E.bk.v[0] == 127 && E.bk.v[2] == 127 && E.bk.v[3] == 127);
	CHECK(E.fx[ENG_FX_VERB].k[0] == 150.0f * (1.0f / 255.0f) && E.fx[ENG_FX_VERB].k[8] == 80.0f * (1.0f / 255.0f));
	CHECK(gp[ENG_GP_COLOR] == 60 && gp[ENG_GP_BANK + ENG_BK_WET] == 90 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 150);
	bk_fader(1, 255);
	run(500);
	CHECK(E.bk.cur == 3 && bk_all(3) && E.fx[ENG_FX_GRAIN].tgt < 0 && !E.gr.in);
	run(50);
	CHECK(E.bank.w1 > 0.0f); /* the ring runs on the wash */
	/* a tap: the second scene, at the press, and it stays; the amount goes up to the top of the
	 * range, 2 a block, the device stays on (no dip, nothing cut) and its settings are the same
	 */
	pull_begin(0);
	key(ENG_T1, true);
	pull_run(0, 1);
	CHECK(E.bk.sc == 1 && E.fx[ENG_FX_VERB].k[0] == 150.0f * (1.0f / 255.0f) && E.fx[ENG_FX_VERB].egn == 10 && E.bk.v[0] == 129);
	pull_run(0, 19);
	key(ENG_T1, false);
	pull_run(0, 100);
	CHECK(E.bk.sc == 1 && E.bk.v[0] == 255 && pull_step == 2 && E.fx[ENG_FX_VERB].egn == 10 && E.slot[0].mute.tgt == 1.0f); /* (no cut in the layer) */
	CHECK(E.fx[ENG_FX_VERB].k[0] == 150.0f * (1.0f / 255.0f) && E.fx[ENG_FX_VERB].k[8] == 160.0f * (1.0f / 255.0f));
	for (int i = 0, lo = 0, hi = 0; i < 300; i++) { /* the second scene: a blink on the beat */
		step();
		lo += E.led[0] == 0;
		hi += E.led[0] == 1023;
		CHECK(i < 299 || (lo > 100 && hi > 100 && E.led[2] == 1023));
	}
	/* the second scene's travel: nothing at the bottom 3 %, just above it just over half, the top all */
	bk_fader(0, 7);
	run(150);
	CHECK(E.bk.sc == 1 && E.bk.v[0] == 0 && !E.gr.von);
	bk_fader(0, 8);
	run(100);
	CHECK(E.bk.v[0] == 128 && E.gr.von);
	bk_fader(0, 131);
	run(50);
	CHECK(E.bk.v[0] == 128 + 123 * 127 / 247);
	bk_fader(0, 255);
	run(100);
	CHECK(E.bk.v[0] == 255);
	/* held: back when let go, to the first scene's half of the same travel */
	pull_begin(3);
	key(ENG_T4, true);
	pull_run(3, 200);
	CHECK(E.bk.sc == 9 && E.bk.v[3] == 255 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 150 && gp[ENG_GP_BANK + ENG_BK_WET] == 180);
	key(ENG_T4, false);
	pull_run(3, 100);
	CHECK(E.bk.sc == 1 && E.bk.v[3] == 127 && pull_step == 2 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 150 && gp[ENG_GP_BANK + ENG_BK_WET] == 90);
	key(ENG_T3, true);
	run(5);
	key(ENG_T3, false);
	run(100);
	CHECK(E.bk.sc == 5 && E.bk.v[2] == 255 && gp[ENG_GP_COLOR] == 120 && gp[ENG_GP_COLOR + 2] == 0 && gp[ENG_GP_COLOR + 3] == 200);
	CHECK(E.fx[ENG_FX_COLOR].k[4] == 0.0f);
	/* Track 2: a tap holds the song's loop; held 2 s: the lift, armed, fires at the Function release */
	key(ENG_T2, true);
	run(5);
	key(ENG_T2, false);
	run(5);
	CHECK(E.gr.lp);
	run(2100);
	CHECK(E.loop_on && !E.bk.lift && bk_all(3) && E.tl[0].lp && E.tl[0].S < E.tl[0].lz); /* the bakes loop with the song */
	key(ENG_T2, true);
	run(900);
	CHECK(!E.bk.lift);
	run(150);
	CHECK(E.bk.lift == 1 && E.bk.cur == 3 && E.bk.sc == 5);
	key(ENG_T2, false);
	run(50);
	CHECK(E.bk.lift == 1 && E.gr.lp && !E.gr.rel); /* (the hold's release is no tap) */
	key(ENG_FN, false);
	run(5);
	CHECK(!E.bk.lift && !E.bk.sc && !E.gr.von && !E.gr.con && !E.gr.bon && !E.gr.lp && !E.loop_on && !E.bk.want);
	run(500);
	CHECK(!E.bk.cur && bk_all(0) && E.underruns == 0);
	CHECK(E.fx[ENG_FX_VERB].tgt < 0 && E.fx[ENG_FX_COLOR].tgt < 0);
	/* armed with the layer latched: the next Function tap; by itself 2 bars on */
	fn_tap();
	fn_tap();
	CHECK(E.gr.layer);
	bk_fader(1, 255);
	bk_fader(0, 200);
	run(500);
	CHECK(E.bk.cur == 3 && E.gr.von);
	key(ENG_T2, true);
	run(1010);
	key(ENG_T2, false);
	CHECK(E.bk.lift == 1);
	run(1800); /* 2 bars at 120: 4 s */
	CHECK(E.bk.lift == 1 && E.bk.cur == 3);
	run(220);
	CHECK(!E.bk.lift && !E.bk.want && !E.gr.von && E.gr.layer);
	run(500);
	bk_fader(1, 255);
	run(500);
	key(ENG_T2, true);
	run(1010);
	key(ENG_T2, false);
	fn_tap();
	CHECK(!E.bk.lift && !E.bk.want && E.gr.layer);
	run(500);
	/* the brake lifts: the devices go at once, the stems are dry again after the tape start */
	bk_fader(1, 255);
	bk_fader(2, 255);
	key(ENG_T3, true);
	run(5);
	key(ENG_T3, false);
	run(500);
	CHECK(E.bk.cur == 3 && E.bk.sc == 4 && E.gr.con);
	key(ENG_FN, true);
	key(ENG_RWD, true);
	run(800);
	CHECK(E.tape && !E.bk.want && !E.bk.sc && !E.gr.con);
	key(ENG_RWD, false);
	run(600);
	key(ENG_FN, false);
	run(800);
	CHECK(!E.tape && !E.bk.cur && bk_all(0) && E.gr.layer);
	CHECK(E.underruns == 0);
	bk_done();
}

/* A set whose devices have a second sound (byte 173 = 2): each scene is its own settings over the
 * fader's whole travel; a swap changes them at the press with the device's wet dipped for a block,
 * the amount as it is; a hold swaps back; the lift goes to the first. With 173 = 1 the second
 * scene's bytes are not read.
 */
static void test_bake_two_sounds(void)
{
	static const uint8_t row[2][17] = {
		{128, 150, 128, 180, 80, 0, 128, 120, 60, 0, 200, 150, 128, 128, 128, 160, 0},
		{128, 230, 160, 255, 200, 60, 100, 200, 0, 140, 128, 230, 90, 200, 180, 200, 90},
	};
	uint8_t set[512] = {0};
	const uint8_t *gp;

	for (int i = 0; i < 2; i++) {
		memcpy(set + 178 + 7 * i, row[i], 7);
		memcpy(set + 479 + 9 * i, row[i] + 7, 9);
		set[497 + 2 * i] = row[i][16];
	}
	bk_setup(3, true);
	gp = E.gr.p;
	set[173] = 1;
	eng_wash_cfg(&E.cfg, set);
	CHECK(E.cfg.wsc_on && !E.cfg.wsc_two);
	set[173] = 2;
	eng_wash_cfg(&E.cfg, set);
	CHECK(E.cfg.wsc_on && E.cfg.wsc_two && !memcmp(E.cfg.wsc, row, sizeof(row)));
	E.cfg.snap_on = ENG_SNAP_OFF;
	key(ENG_FN, true);
	step();
	bk_fader(0, 255);
	bk_fader(2, 255);
	bk_fader(3, 255);
	bk_fader(1, 255);
	run(500);
	/* the first scene: the whole device at the fader's top */
	CHECK(!E.bk.sc && E.bk.v[0] == 255 && E.bk.v[2] == 255 && E.bk.v[3] == 255 && E.bk.cur == 3);
	CHECK(gp[ENG_GP_VERB] == 160 && gp[ENG_GP_COLOR] == 120 && gp[ENG_GP_BANK + ENG_BK_WET] == 180 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 150);
	/* a tap on each: the second's settings, the amounts as they are */
	static const int tk[3] = {ENG_T1, ENG_T3, ENG_T4};
	for (int i = 0; i < 3; i++) {
		key(tk[i], true);
		step();
		CHECK(i != 0 || E.fx[ENG_FX_VERB].egn < 10);
		run(5);
		key(tk[i], false);
		run(50);
	}
	CHECK(E.bk.sc == 13 && !E.bk.swc && E.bk.v[0] == 255 && E.bk.v[2] == 255 && E.bk.v[3] == 255);
	CHECK(gp[ENG_GP_VERB] == 200 && gp[ENG_GP_COLOR] == 200 && gp[ENG_GP_COLOR + 2] == 140 && E.bk.cn == 90);
	CHECK(gp[ENG_GP_BANK + ENG_BK_WET] == 255 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 230 && E.fx[ENG_FX_VERB].egn == 10);
	/* the second's travel is whole too: a low fader is a low amount */
	bk_fader(0, 40);
	run(200);
	CHECK(E.bk.v[0] == 40 && E.gr.von);
	/* held: back when let go */
	key(ENG_T4, true);
	run(200);
	CHECK(E.bk.sc == 5 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 150);
	key(ENG_T4, false);
	run(50);
	CHECK(E.bk.sc == 13 && gp[ENG_GP_BANK + ENG_BK_DECAY] == 230);
	/* the lift: all first scenes */
	key(ENG_T2, true);
	run(1010);
	key(ENG_T2, false);
	key(ENG_FN, false);
	run(500);
	CHECK(!E.bk.sc && !E.bk.swc && !E.gr.von && !E.gr.con && !E.gr.bon && !E.bk.cur && E.underruns == 0);
	bk_done();
}

/* A song change under a bake: each slot the roll takes to the next song plays that song's bake of
 * its stem at the level the wash is at, from its first sample there (no stem of either song's
 * washed ones is read); the fader's bottom lands in the new song.
 */
static void test_bake_song_change(void)
{
	bk_setup(3, true);
	key(ENG_FN, true);
	step();
	bk_fader(1, 170);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(E.bk.cur == 2 && bk_all(2) && E.bk.tl == 0);
	cue_next(1);
	int j = E.cue;

	CHECK(j > 0 && E.tl[j].song.nbake == 3);
	P.lo = LBA(1) + 1; /* the new song's washed stems: never read */
	P.hi = LBA(1) + 1 + 2 * BK_H;
	P.hits = 0;
	take_all(ENG_FWD);
	for (int b = 0; b < 8000 && E.lead != j; b++) {
		step();
		CHECK(!E.bk.st && E.bk.cur == 2);
	}
	CHECK(E.lead == j);
	run(2500);
	CHECK(E.bk.tl == j && E.bk.cur == 2 && !E.bk.st && bk_all(2) && bk_voices() == 4);
	for (int n = 0; n < 4; n++) {
		CHECK(E.voice[E.slot[n].va].tl == j);
	}
	CHECK(E.voice[E.slot[0].va].lba == LBA(1) + 1 + (4 + 1) * BK_H);
	CHECK(P.hits == 0 && E.underruns == 0 && E.nacks == 0);
	P.hi = 0;
	/* the fader's bottom: the new song's stems */
	key(ENG_FN, true);
	step();
	bk_fader(1, 0);
	run(500);
	CHECK(!E.bk.cur && bk_all(0) && E.underruns == 0);
	bk_done();
}

/* The layer's color and space on the wash only (set byte 500 = 2): with the wash at its bottom
 * they have nothing to act on (the mix is the one with them down); with a bake in they are on it
 * alone, another sound than on the whole mix.
 */
static uint32_t bake_own_run(bool grp, bool wash, bool dev)
{
	uint32_t h = 0;

	bk_setup(3, true);
	E.cfg.w_grp = grp;
	key(ENG_FN, true);
	step();
	if (wash) {
		bk_fader(1, 170);
	}
	if (dev) {
		bk_fader(2, 255);
		bk_fader(0, 255);
	}
	run_to(140000); /* (the same place in the song whatever was moved) */
	CHECK(E.gr.con == dev && E.gr.von == dev && E.bk.cur == (wash ? 2 : 0));
	for (int b = 0; b < 200; b++) {
		step();
		h = eng_crc32((const uint8_t *)out, sizeof(out)) ^ (h << 1 | h >> 31);
	}
	CHECK(E.underruns == 0 && E.nacks == 0);
	bk_done();
	return h;
}

static void test_bake_own(void)
{
	uint32_t dry = bake_own_run(true, false, false);

	CHECK(bake_own_run(true, false, true) == dry);  /* the wash only, and no wash: nothing */
	CHECK(bake_own_run(false, false, true) != dry); /* the whole mix: the stems through them */
	CHECK(bake_own_run(true, true, true) != bake_own_run(false, true, true));
}

/* The same by hand, slot by slot: the lead stays the song before (it changes at a take's end, or
 * with a scene); a slot mixed in plays the next song's bake of its stem at the wash's level if
 * that stem is washed there, else the stem.
 */
static void test_bake_mix_in(void)
{
	bk_setup(3, true);
	key(ENG_FN, true);
	step();
	bk_fader(1, 170);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(E.bk.cur == 2 && bk_all(2));
	cue_next(1);
	int j = E.cue;

	CHECK(j > 0 && E.tl[j].song.nbake == 3);
	for (int n = 0; n < 3; n++) {
		mix_in(n);
		run(50);
		CHECK(E.lead == 0 && E.slot[n].vb < 0 && E.voice[E.slot[n].va].tl == j && !E.voice[E.slot[n].va].under);
		CHECK(E.bk.tl == 0 && E.bk.cur == 2 && !E.bk.st && bk_at(n) == (n < 2 ? 2 : 0));
	}
	CHECK(E.voice[E.slot[3].va].tl == 0 && E.underruns == 0);
	take_all(ENG_FWD);
	for (int b = 0; b < 8000 && E.lead != j; b++) {
		step();
	}
	run(2500);
	CHECK(E.lead == j && E.bk.tl == j && E.bk.cur == 2 && bk_all(2));
	key(ENG_FN, true);
	step();
	bk_fader(1, 0);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(!E.bk.cur && bk_all(0) && E.underruns == 0);
	bk_done();
}

static void scene_make(int k, const int *song, const int *stem, const uint8_t *fl,
		       const uint8_t *mac, uint32_t bpm, uint8_t lead, uint8_t loop, uint8_t lmask,
		       const uint8_t *lanes, const uint8_t *chains);
static void scene_list(int n);
static void cue_scene(void);

/* A scene makes the next song the lead with a slot left on the song before (its fourth: no washed
 * stem): that stem plays on, the washed ones play the next song's bakes.
 */
static void test_bake_scene(void)
{
	static const int song[4] = {1, 1, 1, -1}, stem[4] = {0, 1, 2, 0};
	int pk = 0;

	bk_setup(3, true);
	scene_make(0, song, stem, NULL, NULL, 0, 0, 0, 0, NULL, NULL);
	scene_list(1);
	key(ENG_FN, true);
	step();
	bk_fader(1, 170);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(E.bk.cur == 2 && bk_all(2));
	cue_scene();
	take_all(ENG_FWD);
	for (int b = 0; b < 8000 && E.lead == 0; b++) {
		step();
	}
	int j = E.lead;

	run(2500);
	CHECK(j > 0 && E.tl[j].song.lba == LBA(1) && E.bk.tl == j && E.bk.cur == 2 && bk_all(2));
	CHECK(E.voice[E.slot[0].va].tl == j && E.voice[E.slot[3].va].tl == 0 && E.voice[E.slot[3].va].stem == 3);
	for (int n = 0; n < 3; n++) { /* the others cut: it alone is heard */
		tap(ENG_T1 + n);
	}
	run(100);
	for (int b = 0; b < 100; b++) {
		step();
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			pk = abs(out[i]) > pk ? abs(out[i]) : pk;
		}
	}
	CHECK(pk > 100);
	for (int n = 0; n < 3; n++) {
		tap(ENG_T1 + n);
	}
	run(100);
	key(ENG_FN, true);
	step();
	bk_fader(1, 0);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(!E.bk.cur && bk_all(0) && E.underruns == 0);
	bk_done();
}

/* The next song has no bakes: a washed stem a scene leaves on the song before plays its bake on
 * (the layer stays, the fader still picks that song's levels) until the lift; then the layer is
 * the plain one.
 */
static void test_bake_keep(void)
{
	static const int song[4] = {-1, 2, 2, 2}, stem[4] = {0, 1, 2, 3};

	if (NSONG < 3) {
		return;
	}
	bk_setup(3, true);
	scene_make(0, song, stem, NULL, NULL, 0, 0, 0, 0, NULL, NULL);
	scene_list(1);
	key(ENG_FN, true);
	step();
	bk_fader(1, 170);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(E.bk.cur == 2 && bk_all(2));
	cue_scene();
	take_all(ENG_FWD);
	for (int b = 0; b < 8000 && E.lead == 0; b++) {
		step();
	}
	int j = E.lead;

	run(2500);
	CHECK(j > 0 && E.tl[j].song.nbake == 0 && E.bk.tl >= 0 && E.bk.kn == 3 && E.bk.cur == 2 && E.tl[0].used);
	CHECK(E.voice[E.slot[0].va].tl == 0 && bk_at(0) == 2 && bk_all(2) && E.underruns == 0);
	for (int n = 1; n < 4; n++) { /* the new song's stems all play (it has no bakes) */
		CHECK(E.voice[E.slot[n].va].tl == j && !E.voice[E.slot[n].va].bk);
	}
	/* the fader still picks the song before's levels */
	key(ENG_FN, true);
	step();
	bk_fader(1, 255);
	run(500);
	CHECK(E.bk.cur == 3 && bk_at(0) == 3 && E.voice[E.slot[0].va].tl == 0);
	/* the lift: the wash goes, and the layer with it */
	bk_fader(1, 0);
	run(500);
	key(ENG_FN, false);
	run(5);
	CHECK(E.bk.tl < 0 && !E.bk.cur && !E.bk.kn && bk_at(0) == 0 && E.underruns == 0 && E.nacks == 0);
	bk_done();
}

/* Function + fwd held. The wash off: it comes in over a beat (shared out among the washed stems)
 * at the fader's level, or with the fader at its bottom at the deepest level, which the fader
 * takes over when it reaches it. The wash on: the freeze while held (each washed stem's bake loops
 * its next quarter second there and back, no other voice; the other stems play on); let go, the
 * bakes are back on the song, a stem at a time. The gesture neither latches the layer nor lets it
 * go.
 */
static void test_bake_fwd(void)
{
	for (int lat = 0; lat < 2; lat++) {
		uint32_t n0;

		bk_setup(3, true);
		if (lat) {
			fn_tap();
			fn_tap();
		}
		CHECK(E.gr.layer == !!lat);
		n0 = E.nacks;
		key(ENG_FN, true);
		key(ENG_FWD, true);
		run(100);
		CHECK(!E.bk.want && E.spd_i == 0);
		run(160);
		CHECK(E.bk.want == 3 && E.bk.pick && E.bk.to == 3); /* the entry: the deepest */
		run(150);
		CHECK(E.bk.st == 2 && E.bk.len == 250); /* a beat at 120 */
		key(ENG_FWD, false);
		run(5);
		key(ENG_FN, false);
		run(400);
		CHECK(E.bk.cur == 3 && !E.bk.st && bk_all(3) && E.gr.layer == !!lat && E.spd_i == 0 && E.nacks == n0);
		/* the fader takes over when it reaches the level */
		key(ENG_FN, true);
		step();
		bk_fader(1, 60);
		run(100);
		CHECK(E.bk.want == 3 && E.bk.pick);
		bk_fader(1, 250);
		CHECK(!E.bk.pick);
		bk_fader(1, 170);
		run(500);
		CHECK(E.bk.cur == 2 && bk_all(2));
		/* the freeze */
		int64_t s0 = E.voice[E.slot[2].va].ipos, lo = 0, hi = 0;
		int turns = 0, d = 1;

		key(ENG_FWD, true);
		run(260);
		const struct eng_voice *v = &E.voice[E.slot[0].va];

		CHECK(E.bk.frz && v->bk == (2 | 0x80) && v->det && E.voice[E.slot[1].va].bk == (2 | 0x80) && bk_voices() == 4);
		lo = hi = v->ipos;
		for (int b = 0; b < 500; b++) {
			step();
			lo = v->ipos < lo ? v->ipos : lo;
			hi = v->ipos > hi ? v->ipos : hi;
			turns += v->dir != d;
			d = v->dir;
		}
		CHECK(E.bk.frz && lo >= E.bk.fz[0] - 200 && hi <= E.bk.fz[0] + 12 * 2 * ENG_FPB + 200 && hi - lo > 11 * 2 * ENG_FPB && turns >= 3);
		CHECK(E.voice[E.slot[2].va].ipos == E.tl[0].S && E.tl[0].S > s0 + 60000 && bk_voices() == 4); /* the song plays on */
		key(ENG_FWD, false);
		run(3);
		CHECK(!E.bk.frz && (E.slot[0].vb >= 0 || E.slot[1].vb >= 0));
		run(300);
		CHECK(!E.bk.st && E.bk.cur == 2 && bk_all(2) && bk_voices() == 4);
		key(ENG_FN, false);
		run(50);
		CHECK(E.gr.layer == !!lat && E.underruns == 0 && E.nacks == n0);
		bk_done();
	}
}

/* Fader 2 found high (it was stem 2's volume): pushed up from there the grains come in, under
 * Function and with the layer latched; a move under the pickup does nothing. The CPU guard
 * taking the grains: the double flash, and the macro stays out until it has been at its bottom.
 */
static void test_grain_up(void)
{
	for (int lat = 0; lat < 2; lat++) {
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		play_from_start();
		no_thaw();
		fader(1, 700);
		run_to(60000);
		if (lat) {
			fn_tap();
			fn_tap();
			CHECK(E.gr.layer);
		} else {
			key(ENG_FN, true);
		}
		run(5);
		no_thaw();
		fader(1, 710); /* under the pickup (20): nothing */
		run(20);
		CHECK(!E.gr.in);
		fader(1, 730); /* up from where it stood */
		run(40);
		CHECK(E.gr.in && E.fx[ENG_FX_GRAIN].on && E.gr.v[ENG_GR_MACRO] == 730 >> 2);
		uint32_t n = E.nacks, f = E.cpu_fades;

		while (E.gr.in && E.cpu_fades < f + 8) { /* the guard: what is beside them, then the grains */
			eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
			run(15);
		}
		CHECK(!E.gr.in && E.nacks == n + (E.cpu_fades - f));
		fader(1, 800); /* still up: stays out */
		run(40);
		CHECK(!E.gr.in);
		fader(1, 0);
		run(40);
		fader(1, 400);
		run(40);
		CHECK(E.gr.in);
		fader(1, 0);
		run(40);
		key(ENG_FN, false);
		run(300);
	}
	printf("  granular from a high fader: an upward move brings the grains in (held and latched); a guard fade flashes\n");
}

static void test_grain_cue(void)
{
	const struct eng_inst *x = &E.fx[ENG_FX_GRAIN];
	const int64_t bar = 4 * 24000; /* 120 BPM */
	uint32_t n0, w0;

	gr_setup();
	n0 = E.nacks;
	run_to(bar + 30000); /* bar 2, a beat and a bit in */
	int64_t lag = E.M - E.tl[0].S; /* the song against the master clock */

	gr_tap(ENG_T4); /* from dry: the grains are all there is (full wet), the window holds */
	w0 = E.grain.w;
	run(20);
	CHECK(E.gr.frz && E.gr.in && E.grain.frozen && E.grain.w == w0 && E.led[3] == 1023);
	CHECK(E.gr.mark == bar - lag && E.grain.wet > 0.99f && x->tgt == ENG_TGT_MASTER);
	run_to(3 * bar + 20000);
	gr_tap(ENG_T4); /* off: on the next bar line; frozen until then */
	CHECK(E.npend == 1 && E.gr.in && E.gr.frz && E.gr.hold);
	run_to(4 * bar - ENG_BLOCK);
	CHECK(E.gr.in && E.grain.frozen && E.tl[0].S > 3 * bar - lag);
	run_to(4 * bar + ENG_BLOCK);
	int64_t want = bar - lag + (E.M - 4 * bar);

	/* on the bar line: the song is at the marker, in phase; the grains go */
	CHECK(E.tl[0].S >= want - ENG_BLOCK && E.tl[0].S <= want + ENG_BLOCK);
	CHECK(!E.gr.in && !E.gr.frz && E.gr.mark < 0 && !x->on);
	run(14);
	CHECK(x->tgt < 0 && !E.gr.hold && E.slot[0].mute.tgt == 1.0f && E.nacks == n0);
	/* over rolling grains: the macro stays where its fader is, and out until back at its bottom */
	fader(1, 1000);
	run(12);
	gr_tap(ENG_T4);
	run(4);
	gr_tap(ENG_T4);
	gr_tap(ENG_T4); /* again before the line: at once */
	CHECK(!E.gr.frz && !E.gr.in && E.npend == 0 && E.gr.v[ENG_GR_MACRO] == 250);
	run(14);
	fader(1, 900);
	run(2);
	CHECK(x->tgt < 0);
	fader(1, 0);
	run(2);
	fader(1, 900);
	run(2);
	CHECK(E.gr.in);
	/* a stop while frozen: the freeze and its marker go; stopped, the key nacks */
	gr_tap(ENG_T4);
	CHECK(E.gr.frz && E.gr.mark >= 0);
	key(ENG_PLAY, true);
	run(520);
	key(ENG_PLAY, false);
	run(60);
	CHECK(!E.playing && !E.gr.frz && E.gr.mark < 0 && !E.gr.hold);
	n0 = E.nacks;
	gr_tap(ENG_T4);
	CHECK(!E.gr.frz && E.nacks == n0 + 1);
	key(ENG_FN, false);
	run(2);
}

/* Frozen, the stems stop rendering (as cut slots: their positions run on) and the model
 * credits them: what did not fit beside four stems fits beside the frozen grains.
 */
static void test_grain_stems(void)
{
	struct eng_cfg c;
	const struct eng_inst *x = &E.fx[ENG_FX_GRAIN];

	eng_cfg_default(&c);
	c.rd_req_us = c.rd_blk_us = 0;
	c.capacity = 1300;
	c.half = lofi_half;
	setup_cfg(0, &c); /* the device's cost table */
	E.cfg.pads = ENG_PAD_GRAIN;
	E.cfg.ghold = 1;
	E.cfg.snap_on = ENG_SNAP_OFF;
	play_from_start();
	run_to(60000);
	key(ENG_FN, true);
	step();
	int b4 = eng_fx_budget(&E), idle = eng_fx_cycles(&E);
	int stem = c.cost[ENG_CY_VOICE] - c.cost[ENG_CY_CUT];

	fader(1, 1000);
	run(12);
	int roll = eng_fx_cycles(&E);

	CHECK(E.gr.in && eng_fx_budget(&E) == b4 && roll == idle + c.cost[ENG_CY_GRAIN]);
	/* rolling beside four stems: no room for the crush action's color */
	uint32_t n0 = E.nacks;

	CHECK(roll + c.cost[ENG_CY_COLOR] > b4);
	gr_tap(ENG_T3);
	CHECK(E.nacks == n0 + 1 && E.fx[ENG_FX_COLOR].tgt < 0);
	gr_tap(ENG_T4);
	run(4);
	CHECK(E.gr.hold && eng_fx_budget(&E) == b4 + 4 * stem && eng_fx_cycles(&E) == roll);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].mute.tgt == 0.0f && !E.slot[n].cut && E.voice[E.slot[n].va].stale);
	}
	int64_t s0 = E.tl[0].S, m0 = E.M;

	/* frozen: the stems' cycles admit it */
	key(ENG_T3, true);
	run(50);
	CHECK(E.nacks == n0 + 1 && E.fx[ENG_FX_COLOR].tgt == ENG_TGT_MASTER);
	CHECK(E.tl[0].S - s0 == E.M - m0 && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	/* the freeze off with the action still held: the stems wait for the cap; the color lets go
	 * first, then they return
	 */
	E.beat_q = 0; /* no tempo: at once */
	key(ENG_T4, true);
	step();
	CHECK(E.gr.hold && !E.gr.frz && E.slot[0].mute.tgt == 0.0f);
	run(14);
	CHECK(!E.gr.hold && E.fx[ENG_FX_COLOR].tgt < 0 && x->tgt < 0);
	for (int n = 0; n < 4; n++) {
		CHECK(E.slot[n].mute.tgt == 1.0f && !E.slot[n].cut);
	}
	CHECK(E.nacks == n0 + 1 && eng_fx_budget(&E) == b4 && eng_fx_cycles(&E) == idle);
	key(ENG_T4, false);
	key(ENG_T3, false);
	key(ENG_FN, false);
	run(2);
}

/* Hold the song (the default granular hold): Track 4 loops the songs from the next bar line
 * (4 bars, or the set's 2 / 1), the window keeps rolling; again: the loop lets go at its end
 * and the song carries on, no jump.
 */
static void test_grain_hold(void)
{
	const int64_t bar = 4 * 24000;
	uint32_t n0, w0;

	for (int gb = 0; gb < 3; gb++) {
		const int64_t len = bar * (4 >> gb);

		gr_setup();
		E.cfg.ghold = 0;
		E.cfg.gbars = (uint8_t)gb;
		int8_t e0 = E.loop_e;
		int64_t lag = E.M - E.tl[0].S;

		const int64_t lb = (E.M / bar + 1) * bar; /* the next bar line */

		n0 = E.nacks;
		gr_tap(ENG_T4);
		CHECK(E.gr.lp && !E.loop_on && E.npend == 1 && !E.gr.frz && !E.gr.hold && E.led[3] == 1023);
		run_to(lb + ENG_BLOCK);
		CHECK(E.loop_on && E.tl[0].lp && E.tl[0].la == lb - lag && E.tl[0].lz - E.tl[0].la == len);
		fader(1, 600); /* the grains over the loop: the window rolls on, nothing is marked */
		run(12);
		w0 = E.grain.w;
		run(10);
		CHECK(E.gr.in && E.grain.w != w0 && E.gr.mark < 0 && E.slot[0].mute.tgt == 1.0f);
		run_to(lb + len + 20000); /* its second pass */
		CHECK(E.tl[0].S < lb - lag + len && E.tl[0].S >= lb - lag);
		gr_tap(ENG_T4); /* let go: at the loop's end */
		CHECK(E.gr.rel && E.loop_on);
		run_to(lb + 2 * len - 4 * ENG_BLOCK);
		CHECK(E.loop_on && E.gr.lp);
		run_to(lb + 2 * len + 10 * ENG_BLOCK);
		/* the song carries on past the loop's end, as if the loop had played once */
		CHECK(!E.loop_on && !E.gr.lp && !E.gr.rel && E.loop_e == e0 && E.gr.in);
		CHECK(E.tl[0].S == E.M - lag - len && E.nacks == n0);
		key(ENG_FN, false);
		run(2);
	}
	/* one loop at a time: over the player's loop a nack; Play releases the held loop */
	gr_setup();
	E.cfg.ghold = 0;
	key(ENG_FN, false);
	run(2);
	key(ENG_PLAY, true);
	run(3);
	key(ENG_PLAY, false);
	run(60);
	CHECK(E.loop_on && E.loop_latch);
	key(ENG_FN, true);
	step();
	n0 = E.nacks;
	gr_tap(ENG_T4);
	CHECK(E.nacks == n0 + 1 && !E.gr.lp);
	key(ENG_FN, false);
	run(2);
	key(ENG_PLAY, true);
	run(3);
	key(ENG_PLAY, false);
	run(600); /* past the triple tap's window */
	CHECK(!E.loop_on);
	key(ENG_FN, true);
	step();
	gr_tap(ENG_T4);
	run_to((E.M / bar + 1) * bar + ENG_BLOCK);
	CHECK(E.gr.lp && E.loop_on);
	key(ENG_FN, false);
	run(2);
	key(ENG_PLAY, true);
	run(3);
	key(ENG_PLAY, false);
	run(3);
	CHECK(!E.loop_on && !E.gr.lp);
}

/* The held loop let go with the song a step up (reads a block late): the song plays on past the
 * loop's end on blocks read ahead while the loop was held, whenever the key came: no underrun.
 * (The voices read the wrap only, and a loop let go landed on blocks not read.)
 */
static void test_grain_hold_out(void)
{
	for (int late = 0; late < 4; late++) {
		setup(2, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		gr_plain();
		E.cfg.ghold = 0;
		E.cfg.gbars = 2;
		play_from_start();
		run_to(60000);
		key(ENG_FN, true);
		step();
		bk_tap(ENG_FWD);
		run(400);
		CHECK(E.spd_i == 1 && !E.bpm_steps);
		gr_tap(ENG_T4);
		run(1700); /* some passes: the blocks past its end are long out of the rings */
		CHECK(E.gr.lp && E.loop_on && E.underruns == 0);
		while (E.tl[0].lz - E.tl[0].S > (int64_t)(late * 30 + 2) * 2 * ENG_BLOCK) {
			step();
		}
		gr_tap(ENG_T4);
		run(600);
		CHECK(!E.loop_on && !E.gr.lp && E.tl[0].S > E.tl[0].lz && E.underruns == 0 && P.bad == 0);
		key(ENG_FN, false);
		run(2);
	}
}

/* The Play loop let go shortly before its end: the song plays on past the end on blocks read
 * ahead while the loop was on. (Only the held loop of the wash layer had them read.)
 */
static void test_loop_let_go(void)
{
	for (int d = 1; d < 16; d++) {
		setup(2, 65536);
		play_from_start();
		run(500);
		tap(ENG_PLAY);
		run(600);
		CHECK(E.loop_on && E.tl[0].lp);
		run((int)((E.tl[0].lz - E.tl[0].la) / ENG_BLOCK)); /* a pass: the blocks past its end are out of the rings */
		while (E.tl[0].lz - E.tl[0].S > (int64_t)d * ENG_BLOCK) {
			step();
		}
		tap(ENG_PLAY);
		run(400);
		CHECK(!E.loop_on && E.tl[0].S > E.tl[0].lz && E.underruns == 0 && P.bad == 0);
	}
}

/* A loop whose end is a block's last frame: the voices fetch 2 frames past the end before they
 * wrap, so that next block is read too. (It was not on the path: an underrun at every wrap.)
 */
static void test_loop_block_end(void)
{
	setup(2, 65536);
	play_from_start();
	run(500);
	tap(ENG_PLAY);
	run(600);
	CHECK(E.loop_on && E.tl[0].lp);
	int64_t d = ENG_FPB - 1 - E.tl[0].lz % ENG_FPB, len = E.tl[0].lz - E.tl[0].la;

	E.tl[0].la += d - ENG_FPB;
	E.tl[0].lz += d - ENG_FPB;
	run((int)(3 * len / ENG_BLOCK));
	CHECK(E.loop_on && E.tl[0].lz % ENG_FPB == ENG_FPB - 1 && E.underruns == 0 && P.bad == 0);
}

/* A granular set that also carries the chord settings (bytes 169-171 = 2, as every set packed
 * now does) and a song with a chord sound: Function + Track are the granular actions, so no
 * chord is struck, armed or admitted and no slot is cut for one; the freeze's stopped stems
 * come back with no cut left on any slot.
 */
static void test_grain_chords_inert(void)
{
	static uint8_t rec[512];

	songs_plain();
	song_chord(0, NULL, 0x87); /* pad, G minor */
	setup_cap(0);
	memset(rec, 0, sizeof(rec));
	memcpy(rec, ENG_SET_MAGIC, 8);
	rec[164] = 1 + ENG_PAD_GRAIN;
	rec[169] = rec[170] = rec[171] = 2;
	rec[176] = 2; /* Track 4 = the freeze */
	le32(rec + 508, eng_crc32(rec, 508));
	eng_lanes_set(&E, rec);
	CHECK(E.cfg.pads == ENG_PAD_GRAIN && E.cfg.ch_wide && E.cfg.ch_cut && E.cfg.ch_f3 && E.cfg.ghold == 1);
	play_from_start();
	run_to(60000);
	key(ENG_FN, true);
	step();
	fader(1, 1000); /* the macro: granular on the master */
	run(12);
	fader(2, 300); /* fader 3: the grain size, not the chord filter */
	run(12);
	for (int k = ENG_T1; k <= ENG_T3; k++) {
		gr_tap(k);
		run(40);
	}
	tap(ENG_FWD);
	run(40);
	CHECK(E.gr.in && !E.ch.on && !E.ch.armed && E.ch.xs == -1 && !E.ch.phn && !E.ch.dsp.damp);
	gr_tap(ENG_T4); /* the freeze: the stems stop without a cut */
	run(40);
	CHECK(E.gr.frz && E.gr.hold && !E.ch.on && E.ch.xs == -1);
	for (int i = 0; i < ENG_SLOTS; i++) {
		CHECK(!E.slot[i].cut && E.slot[i].mute.tgt == 0.0f);
	}
	gr_tap(ENG_T4);
	run(1500); /* back on the bar line */
	fader(1, 0);
	run(300);
	key(ENG_FN, false);
	run(600);
	CHECK(!E.gr.frz && !E.gr.hold && !E.gr.in && !E.gcut && !E.ch.on && E.ch.xs == -1);
	for (int i = 0; i < ENG_SLOTS; i++) {
		CHECK(!E.slot[i].cut && E.slot[i].mute.tgt == 1.0f);
	}
	songs_plain();
	printf("  a granular set with the chord settings: no chord, no chord cut; the freeze leaves no cut\n");
}

/* A random key and fader soup in the mode, both holds: whatever the hands did, with every key
 * up, the macro at its bottom and the hold let go, nothing stays held: the stems play, granular
 * is off the master, no loop is left on.
 */
static void test_grain_soup(void)
{
	static const uint8_t keys[] = {ENG_T1, ENG_T2, ENG_T3, ENG_T4, ENG_FN, ENG_PLAY, ENG_RWD, ENG_FWD};
	int bad = 0, over = 0, nan = 0, bank = 0, col = 0, verb = 0;

	for (uint32_t seed = 1; seed <= 60; seed++) {
		uint32_t r = seed * 2654435761u;
		uint16_t dn = 0;

		lofi_sh = seed % 3u == 0; /* every third: a lo-fi song at 24 kHz, with its tape bed */
		lofi_hiss = (uint8_t)lofi_sh;
		make_song(0, 120, 0);
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_GRAIN;
		E.cfg.ghold = seed & 1u;
		E.cfg.gbars = 2;
		play_from_start();
		run_to(30000);
		if (seed % 4u == 2) { /* the default map has no echo-verb: Track 2 throws it here */
			memcpy(E.cfg.gmac[5], (uint8_t[ENG_GM_REC]){(uint8_t)(seed & 8u ? 3 : 1), ENG_GP_VERB, 0, 0, 200,
				0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF}, ENG_GM_REC);
		}
		if (seed & 2u) { /* half begin in the grains: Function held, the granulate macro up */
			key(ENG_FN, true);
			dn |= 1u << ENG_FN;
			run(5);
			no_thaw();
			fader(1, 300);
			step();
			fader(1, 700);
			step();
		}
		for (int i = 0; i < 1500; i++) {
			r = r * 1664525u + 1013904223u;
			if ((r >> 8) % 7u == 0) {
				int k = keys[(r >> 16) % sizeof(keys)];

				/* (never Function + Play held: the stop; Play only as a tap away from Function) */
				if (k == ENG_PLAY && (dn >> ENG_FN & 1u)) {
					k = ENG_T4;
				}
				if (k == ENG_FN && (dn >> ENG_FN & 1u) && (seed & 2u) && (r >> 24) % 4u) {
					k = ENG_T1 + (int)((r >> 26) % 3u); /* ... and stay under Function longer */
				}
				dn ^= (uint16_t)(1u << k);
				key(k, dn >> k & 1u);
			} else if ((r >> 8) % 7u == 1) {
				fader((int)((r >> 16) % 4u), (int)((r >> 20) % 1024u));
			}
			step();
			/* the admit model holds whatever was asked for; the bank's states stay numbers */
			over += eng_fx_cycles(&E) > eng_fx_budget(&E);
			nan += E.bank.peak != E.bank.peak || E.bank.ox[0] != E.bank.ox[0];
			nan += E.color[0].dc[0] != E.color[0].dc[0] || E.verb.lp != E.verb.lp;
			bank += E.gr.bon;
			col += E.gr.con;
			verb += E.gr.von;
		}
		for (size_t i = 0; i < sizeof(keys); i++) {
			key(keys[i], false);
		}
		run(5);
		E.thawn = 0;
		if (!E.playing) {
			continue; /* a stop is a stop */
		}
		key(ENG_FN, true);
		step();
		fader(1, 500);
		step();
		fader(1, 0);
		step();
		for (int i = 0; i < 2 && E.gr.frz; i++) { /* off; still waiting for its line: at once */
			gr_tap(ENG_T4);
		}
		if (E.gr.lp && !E.gr.rel) {
			gr_tap(ENG_T4);
		}
		key(ENG_FN, false);
		run(4700); /* past a 1-bar loop's end and every fade (and off the bar line at every song
			    * speed: a gesture loop left running plays its bar's moves there)
			    */
		for (int n = 0; n < 4; n++) {
			bad += !E.slot[n].cut && E.slot[n].mute.tgt != 1.0f;
		}
		bad += E.gr.in || E.gr.frz || E.gr.hold || E.gr.lp || E.gr.act || E.fx[ENG_FX_GRAIN].tgt >= 0;
		bad += E.gr.bon || E.gr.con || E.gr.von || E.gr.lat || E.fx[ENG_FX_COLOR].tgt >= 0 || E.fx[ENG_FX_VERB].tgt >= 0;
		bad += E.gr.lp || (E.cfg.ghold == 0 && E.loop_on && !E.loop_latch);
	}
	lofi_sh = 0;
	lofi_hiss = 0;
	make_song(0, 120, 0);
	CHECK(bad == 0);
	CHECK(over == 0 && nan == 0 && bank > 100 && col > 100 && verb > 100);
	printf("  grain soup: blocks over the model %d; with the band bank %d, tape color %d, the echo-verb %d\n", over, bank, col, verb);
	if (bad) {
		printf("  grain soup: %d left held\n", bad);
	}
}

static void test_pads(void)
{
	struct eng_song g;

	/* the set bytes: 0 = defaults; a mode this firmware does not play (stabs, pitch) = chords */
	memset(setrec, 0, sizeof(setrec));
	for (int v = 0; v <= 7; v++) {
		static const uint8_t want[8] = {ENG_PAD_CHORDS, ENG_PAD_CHORDS, ENG_PAD_HCUE, ENG_PAD_ROLL,
						ENG_PAD_CHORDS, ENG_PAD_PUNCH, ENG_PAD_CHORDS, ENG_PAD_GRAIN};
		/* 5 was the fx throws of 0.20.0: a set that chose them plays punch pads */

		setup(0, 65536);
		setrec[164] = (uint8_t)v;
		setrec[165] = v == 2 ? 2 : 1;
		setrec[166] = (uint8_t)(v < 4 ? v : 0);
		eng_lanes_set(&E, set_seal());
		CHECK(E.cfg.pads == want[v] && E.cfg.rk_tap == (v == 2 ? ENG_RT_CUE : ENG_RT_LEN));
		CHECK(E.cfg.rk_atap == (v >= 1 && v <= 3 ? v - 1 : ENG_RA_STRUM));
	}
	/* the granular map, bytes 192-478: a set record (fader 4 = pitch) is the set's, the rest the
	 * defaults (fader 3: tone, resting at its center); a target that is not valid (a param past
	 * the last, curve 6) is no target
	 */
	setup(0, 65536);
	setrec[164] = 7;
	memcpy(setrec + 192 + 3 * ENG_GM_REC, (uint8_t[]){1, ENG_GP_PITCH, 0, 0, 255, ENG_GP_N, 0, 0, 255, ENG_GP_SIZE, 6, 0, 7}, 13);
	eng_lanes_set(&E, set_seal());
	CHECK(E.cfg.pads == ENG_PAD_GRAIN && E.cfg.gmac[3][0] == 1 && E.cfg.gmac[3][1] == ENG_GP_PITCH && !E.cfg.gmac[2][0]);
	play_from_start();
	run(20);
	key(ENG_FN, true);
	run(5);
	no_thaw();
	fader(3, 900);
	run(2);
	fader(3, 1023);
	fader(2, 400);
	run(2);
	CHECK(E.gr.p[ENG_GP_PITCH] == 255 && E.gr.p[ENG_GP_SIZE] == 77 && E.gr.p[ENG_GP_BANK + ENG_BK_WET] == 0);
	CHECK(E.gr.p[ENG_GP_TONE] > 95 && E.gr.p[ENG_GP_TONE] < 110);
	key(ENG_FN, false);
	run(2);
	memset(setrec, 0, sizeof(setrec));
	memset(setrec, 0, sizeof(setrec));

	/* hot cues: cue 1 at beat 20, cue 5 (Track 1 + 2) at beat 40; cue 3 empty */
	make_song(0, 120, 0);
	memset(img + 36, 0, 12);
	hc_put(1, 20);
	hc_put(5, 40);
	hc_put(7, 8190);
	CHECK(eng_song_parse(img, 0, SLEN, &g) == 0);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	play_from_start();
	run_to(32000); /* beat 1 +, 40 ms past a 1/16 point: past the late window */
	key(ENG_FN, true);
	step();
	int64_t beat = (E.M / 6000 + 1) * 6000; /* the next 1/16 (36,000: not a beat) */

	key(ENG_T1, true);
	step();
	CHECK(E.tl[0].S < 24000 * 3 && E.npend == 1); /* not yet: on the snap grid */
	run_to(beat - ENG_BLOCK);
	CHECK(E.tl[0].S < 24000 * 3);
	run_to(beat + ENG_BLOCK);
	int64_t want = 20 * 24000 + (E.M - beat);

	CHECK(E.tl[0].S >= want - ENG_BLOCK && E.tl[0].S <= want + ENG_BLOCK);
	key(ENG_T1, false);
	run(20);
	uint32_t n0 = E.nacks;

	run_to((E.M / 6000 + 1) * 6000 + 2000);
	beat = (E.M / 6000 + 1) * 6000;
	key(ENG_T1, true); /* + Track 2 within 30 ms: cue 5 */
	step();
	key(ENG_T2, true);
	run_to(beat + ENG_BLOCK);
	want = 40 * 24000 + (E.M - beat);
	CHECK(E.tl[0].S >= want - ENG_BLOCK && E.tl[0].S <= want + ENG_BLOCK && E.nacks == n0);
	key(ENG_T1, false);
	key(ENG_T2, false);
	run(20);
	key(ENG_T3, true); /* empty: a nack, the song goes on */
	run(300);
	key(ENG_T3, false);
	CHECK(E.nacks == n0 + 1);
	run_to((E.M / 6000 + 1) * 6000 + 2000);
	key(ENG_T2, true);
	step();
	key(ENG_T3, true); /* 2 + 3 = cue 7: past the song's end, none */
	run(300);
	CHECK(E.nacks == n0 + 2);
	key(ENG_T2, false);
	key(ENG_T3, false);
	key(ENG_FN, false);
	run(10);
	CHECK(E.ch.armed == false && !E.ch.on); /* no chord in this mode */
	/* in the late window (10 ms after a 1/16): at once, counted from the point; snap off: at the press */
	for (int off = 0; off < 2; off++) {
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_HCUE;
		E.cfg.snap_on = off ? ENG_SNAP_OFF : ENG_SNAP_FULL;
		play_from_start();
		run_to(off ? 32000 : 36000 + 480);
		key(ENG_FN, true);
		step();
		int64_t m = E.M, from = off ? m : 36000;

		key(ENG_T1, true);
		step();
		want = 20 * 24000 + (E.M - from);
		CHECK(E.npend == 0 && E.tl[0].S >= want - ENG_BLOCK && E.tl[0].S <= want + ENG_BLOCK);
		CHECK(off || m - 36000 > 2 * ENG_BLOCK); /* the lateness is told from a block's rounding */
		key(ENG_T1, false);
		key(ENG_FN, false);
		step();
	}
	/* a pair whose first key fell in the late window: the pair's cue, placed as one jump */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	play_from_start();
	run_to(36000 + 480);
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	step();
	key(ENG_T2, true);
	step();
	want = 40 * 24000 + (E.M - 36000);
	CHECK(E.npend == 0 && E.tl[0].S >= want - ENG_BLOCK && E.tl[0].S <= want + ENG_BLOCK);
	key(ENG_T1, false);
	key(ENG_T2, false);
	key(ENG_FN, false);
	step();
	printf("  hot cues: Function + Track 1 -> beat 20 on the next 1/16 (late window: at once, on the grid; snap off: at the press), 1 + 2 -> cue 5, empty / past the end nack\n");

	/* loop-roll pads: 1/8 (Track 2) while held, Track 4 = 1/32 now; slip at release */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_ROLL;
	play_from_start();
	run_to(50000);
	key(ENG_FN, true);
	step();
	key(ENG_T2, true);
	run(100);
	CHECK(E.loop_on && E.tl[0].lz - E.tl[0].la == 12000 && E.pad.fired);
	int64_t m0 = E.pad.m, la = E.tl[0].la;

	key(ENG_T4, true);
	run(10);
	CHECK(E.loop_on && E.tl[0].lz - E.tl[0].la == 3000 && E.tl[0].S >= la && E.tl[0].S < la + 3000);
	key(ENG_T4, false); /* Track 2 still held: back to its 1/8 */
	run(10);
	CHECK(E.loop_on && E.tl[0].lz - E.tl[0].la == 12000);
	key(ENG_T2, false);
	step();
	CHECK(!E.loop_on && E.loop_e == 0 && !E.pad.key);
	want = la + (E.M - m0);
	CHECK(E.tl[0].S >= want - ENG_BLOCK && E.tl[0].S <= want + ENG_BLOCK); /* slip */
	key(ENG_PLAY, true); /* under Function: jam / stop, not a loop */
	key(ENG_PLAY, false);
	key(ENG_FN, false);
	step();
	/* a latched master loop of the player's own: the pads nack */
	key(ENG_PLAY, true);
	step();
	key(ENG_PLAY, false);
	run(300);
	n0 = E.nacks;
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	step();
	CHECK(E.nacks == n0 + 1 && !E.pad.key);
	key(ENG_T1, false);
	key(ENG_FN, false);
	step();
	printf("  roll pads: 1/8 held, 1/32 by another pad, the song slips on at release\n");

	/* punch pads: slot n's macro at its stored depth while held, out of a macro that is up */
	for (int off = 0; off < 2; off++) {
		setup(0, 65536);
		E.cfg.pads = ENG_PAD_PUNCH;
		E.cfg.snap_on = off ? ENG_SNAP_OFF : ENG_SNAP_FULL;
		play_from_start();
		run(50);
		key(ENG_FN, true);
		step();
		fader(1, 600); /* Function + fader 2: the depth */
		run(200);
		key(ENG_FN, false);
		run(5);
		float d = E.slot[1].mac.v;
		uint8_t dep = E.pad.dep[1];

		CHECK(d > 0.55f && d < 0.62f && E.slot[1].mout && dep == (uint8_t)(d * 255.0f + 0.5f));
		/* the macro is up: the pad punches it out, the release brings it back */
		for (int dn = 1; dn >= 0; dn--) {
			run_to((E.M / 6000 + 1) * 6000 + 2000); /* past the late window */
			if (dn) {
				key(ENG_FN, true);
				step();
			}
			int64_t pt = (E.M / 6000 + 1) * 6000;
			float was = E.slot[1].mac.v;

			key(ENG_T2, dn);
			step();
			if (!off) { /* on the snap grid */
				CHECK(E.slot[1].mac.v == was && E.npend == 1);
				run_to(pt - ENG_BLOCK);
				CHECK(E.slot[1].mac.v == was);
				run_to(pt + ENG_BLOCK);
			}
			run(2);
			CHECK(dn ? E.slot[1].mac.v == 0.0f && !E.slot[1].mout
				 : fabsf(E.slot[1].mac.v - d) < 1.0f / 255.0f && E.slot[1].mout);
			CHECK(E.npend == 0 && E.pad.dep[1] == dep && E.slot[1].mwait);
		}
		/* the fader takes it to the bottom: the depth stays, two pads punch two slots in */
		run(50); /* past the release's thaw window: the next read is a move */
		fader(1, 0);
		run(200);
		key(ENG_FN, false);
		run(5);
		CHECK(E.slot[1].mac.v == 0.0f && E.pad.dep[1] == dep && !E.pad.dep[2]);
		run_to((E.M / 6000 + 1) * 6000 + 2000);
		key(ENG_FN, true);
		step();
		key(ENG_T2, true);
		key(ENG_T3, true);
		run(off ? 3 : 70);
		CHECK(fabsf(E.slot[1].mac.v - d) < 1.0f / 255.0f && E.slot[1].mout);
		CHECK(E.slot[2].mac.v == 1.0f && E.slot[2].mout); /* never set: full */
		CHECK(E.slot[0].mac.v == 0.0f && E.slot[3].mac.v == 0.0f);
		key(ENG_T2, false);
		run(off ? 3 : 70);
		CHECK(E.slot[1].mac.v == 0.0f && !E.slot[1].mout && E.slot[2].mac.v == 1.0f);
		key(ENG_FN, false); /* Function up ends a punch too */
		run(off ? 3 : 70);
		CHECK(E.slot[2].mac.v == 0.0f && !E.slot[2].mout && !E.pad.thr && !E.pad.out);
		CHECK(E.pad.dep[1] == dep && !E.pad.dep[2]); /* the depths survive */
		key(ENG_T3, false);
		run(5);
		CHECK(E.slot[2].mac.v == 0.0f && E.npend == 0);
	}
	/* let go before the press landed: the punch keeps its length from the grid point */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_PUNCH;
	play_from_start();
	run_to(32000);
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(4);
	key(ENG_T1, false);
	step();
	CHECK(E.npend == 2 && E.slot[0].mac.v == 0.0f);
	run_to(36000 + ENG_BLOCK);
	CHECK(E.slot[0].mac.v == 1.0f && E.npend == 1);
	run(6);
	CHECK(E.slot[0].mac.v == 0.0f && E.npend == 0);
	key(ENG_FN, false);
	run(5);
	/* no room for the macro's effects: the nack, nothing engages, and the release clears it */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_PUNCH;
	E.cfg.snap_on = ENG_SNAP_OFF;
	play_from_start();
	run(50);
	E.cfg.cost[ENG_CY_OVERHEAD] += eng_fx_budget(&E) - eng_fx_cycles(&E) + 1;
	uint32_t pn = E.nacks;
	int pcy = eng_fx_cycles(&E);

	key(ENG_FN, true);
	step();
	key(ENG_T4, true);
	run(5);
	CHECK(E.nacks > pn && E.slot[3].mno && eng_fx_cycles(&E) == pcy && E.slot[3].send == 0.0f);
	CHECK(E.slot[3].dj == 0.0f && !E.slot[3].mblend && !E.pad.dep[3]);
	for (int i = 0; i < ENG_FX_N; i++) {
		CHECK(!(E.fx[i].on && E.fx[i].by == 3));
	}
	pn = E.nacks;
	key(ENG_T4, false);
	key(ENG_FN, false);
	run(5);
	CHECK(E.nacks == pn && E.slot[3].mac.v == 0.0f && !E.slot[3].mno && !E.slot[3].mout);
	printf("  punch pads: the macro at its stored depth while held (snap: both edges on the grid), out of a macro that is up, two pads, never set = full, refused = the nack\n");

	/* the home rocker tap as cue: fwd = the next item */
	make_song(0, 120, 0);
	songs_plain();
	setup(0, 65536);
	E.cfg.rk_tap = ENG_RT_CUE;
	uint16_t c0 = E.cue_idx;

	run(5);
	key(ENG_FWD, true);
	run(5);
	key(ENG_FWD, false);
	run(5);
	CHECK(E.nitems < 2 || E.cue_idx == c0 + 1);
	key(ENG_RWD, true);
	run(5);
	key(ENG_RWD, false);
	run(5);
	CHECK(E.cue_idx == c0);
	printf("  rocker tap = cue: fwd next, rwd previous (items %d)\n", E.nitems);
}

/* The armed rocker tap as a walk: inversion up / down, octave up / down; the chord retunes. */
/* ---- gesture loops: a rocker side held, then Function ---- */

#define BAR 96000 /* song 1: 120 BPM, 4 beats */

static void gl_tap(int rocker)
{
	key(rocker, true);
	jstep();
	key(ENG_FN, true);
	jstep();
	key(ENG_FN, false);
	jstep();
	key(rocker, false);
	jstep();
}

/* A take of one bar from bar line 2: armed in bar 1, closed 10 ms after bar line 3. */
static void gl_take_begin(void)
{
	play_from_start();
	run_to(BAR + 50000);
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_ARM);
	run_to(2 * BAR - 96);
	CHECK(E.gl.st == ENG_GL_ARM);
	run_to(2 * BAR + 192);
	CHECK(E.gl.st == ENG_GL_REC && E.gl.bar == 0 && E.gl.n == 0);
}

static void gl_take_end(void)
{
	run_to(3 * BAR + 480);
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.bars == 1 && E.gl.bar == 0);
}

/* A gesture loop in the granular mode takes a fader's ride as it takes a flavor macro's: the
 * granulate macro raised over beat 2 comes back every bar, the grains with it.
 */
static void test_gl_grain(void)
{
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_GRAIN;
	gl_take_begin();
	run_to(2 * BAR + 20000);
	key(ENG_FN, true);
	run_to(2 * BAR + 24000);
	fader(1, 700);
	run_to(2 * BAR + 36000);
	CHECK(E.gr.in && E.gl.n >= 1);
	run_to(2 * BAR + 48000);
	fader(1, 0);
	run_to(2 * BAR + 60000);
	CHECK(!E.gr.in && E.gl.n >= 2);
	key(ENG_FN, false);
	run_to(2 * BAR + 70000);
	gl_take_end();
	for (int bar = 3; bar < 5; bar++) {
		run_to(bar * (int64_t)BAR + 12000);
		CHECK(!E.gr.in);
		run_to(bar * (int64_t)BAR + 36000);
		CHECK(E.gr.in && E.gr.v[1] == 175 && E.fx[ENG_FX_GRAIN].tgt == ENG_TGT_MASTER);
		run_to(bar * (int64_t)BAR + 60000);
		CHECK(!E.gr.in && E.gr.v[1] == 0);
	}
}

static void test_gloop(void)
{
	int64_t on = 0, off = 0;
	uint32_t n0;

	/* cuts: a momentary cut of slot 1 over beat 2, looped where it was played */
	setup(0, 65536);
	gl_take_begin();
	run(25);
	for (int i = 0, lo = 0, hi = 0; i < 40; i++) { /* taking: the beat's LED alone, flickering */
		step();
		lo += E.led[4] == 0;
		hi += E.led[4] == 1023;
		CHECK(E.led[5] == 0 && E.led[6] == 0 && E.led[7] == 0 && (i < 39 || (lo > 8 && hi > 8)));
	}
	run_to(2 * BAR + 24000);
	key(ENG_T1, true);
	step();
	on = E.M - ENG_BLOCK;
	CHECK(E.slot[0].cut);
	run_to(2 * BAR + 48000);
	key(ENG_T1, false);
	step();
	off = E.M - ENG_BLOCK;
	CHECK(!E.slot[0].cut && E.gl.n == 2);
	gl_take_end();
	for (int bar = 3; bar < 6; bar++) {
		bool was = false;
		int64_t a = 0, z = 0;

		while (E.M < (bar + 1) * (int64_t)BAR - 9600) {
			step();
			int beat = (int)(E.M % BAR / 24000);

			if (E.slot[0].cut != was) {
				*(was ? &z : &a) = E.M - ENG_BLOCK - (bar - 2) * (int64_t)BAR;
				was = !was;
			}
			/* looping: the Play row's dark LEDs glow; the last beat: the row blinks */
			CHECK(beat == 3 || E.led[4 + (beat + 1) % 4] == 23 || E.npend || E.M % 24000 < 3200);
			CHECK(beat != 3 || (E.led[4] == E.led[5] && E.led[5] == E.led[6] && E.led[6] == E.led[7]));
		}
		CHECK(a >= on - 2 * ENG_BLOCK && a <= on + 2 * ENG_BLOCK); /* within a tick and a block */
		CHECK(z >= off - 2 * ENG_BLOCK && z <= off + 2 * ENG_BLOCK && !E.slot[0].cut);
	}
	/* the hand wins: its tap latches the cut before the loop's; the lane is out for the pass */
	run_to(6 * BAR + 12000);
	tap(ENG_T1);
	CHECK(E.slot[0].cut && (E.gl.taken & 1u));
	run_to(6 * BAR + 60000);
	CHECK(E.slot[0].cut); /* the loop's un-cut did not play */
	run_to(7 * BAR + 12000);
	CHECK(E.slot[0].cut && !E.gl.taken); /* the next pass: the lane is back */
	run_to(7 * BAR + 60000);
	CHECK(!E.slot[0].cut);
	/* a Track still down at the wrap keeps its lane one pass more */
	run_to(8 * BAR - 9600);
	key(ENG_T1, true);
	run_to(8 * BAR + 36000);
	CHECK(E.slot[0].cut && (E.gl.taken & 1u));
	key(ENG_T1, false);
	run_to(8 * BAR + 60000);
	CHECK(!E.slot[0].cut);
	/* rwd + Function: the loop goes on the snap grid, the cut it holds lets go */
	run_to(9 * BAR + 38500);
	CHECK(E.slot[0].cut);
	gl_tap(ENG_RWD);
	CHECK(E.gl.st == ENG_GL_PLAY && E.npend == 1 && E.slot[0].cut);
	run_to(9 * BAR + 42000 + 192);
	CHECK(E.gl.st == ENG_GL_OFF && !E.slot[0].cut && E.slot[0].mute.tgt == 1.0f && !E.npend);
	run_to(10 * BAR + 36000);
	CHECK(!E.slot[0].cut);
	/* a close in the middle of a bar lands on the next bar line; armed, the key again: nothing */
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_ARM);
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_OFF);
	gl_tap(ENG_FWD);
	run_to(11 * BAR + 30000);
	CHECK(E.gl.st == ENG_GL_REC);
	gl_tap(ENG_FWD); /* inside the first bar: one bar, not none */
	CHECK(E.gl.st == ENG_GL_END);
	run_to(12 * BAR - 96);
	CHECK(E.gl.st == ENG_GL_END);
	run_to(12 * BAR + 192);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.bars == 1 && E.gl.n == 0);
	run_to(12 * BAR + 30000);
	gl_tap(ENG_FWD); /* over a loop: a new take, the old one gone */
	CHECK(E.gl.st == ENG_GL_ARM);
	/* stopped: it goes */
	key(ENG_FN, true);
	step();
	key(ENG_PLAY, true);
	run(520);
	key(ENG_PLAY, false);
	key(ENG_FN, false);
	run(3);
	CHECK(!E.playing && E.gl.st == ENG_GL_OFF);
	gl_tap(ENG_FWD); /* no bar clock: a nack */
	CHECK(E.gl.st == ENG_GL_OFF);
	printf("  gesture loop: a cut on %lld..%lld of the bar loops there, the hand's tap wins a pass\n",
	       (long long)(on - 2 * BAR), (long long)(off - 2 * BAR));

	/* a take left open closes by itself at ENG_GL_BARS bars; a 2-bar close inside the late window */
	setup(0, 65536);
	gl_take_begin();
	run_to(4 * BAR + 480);
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.bars == 2);
	gl_tap(ENG_FWD);
	run_to(5 * BAR + 192);
	CHECK(E.gl.st == ENG_GL_REC);
	run_to(12 * BAR - 96);
	CHECK(E.gl.st == ENG_GL_REC && E.gl.bar == ENG_GL_BARS - 1);
	run_to(12 * BAR + 192);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.bars == ENG_GL_BARS);

	/* a tempo change (the lead goes to a 100 BPM song, the master glides there over 2 bars): the
	 * loop's cut stays on beats 2 and 3 of the bar clock
	 */
	setup(0, 65536);
	gl_take_begin();
	run_to(2 * BAR + 24000);
	key(ENG_T1, true);
	run_to(2 * BAR + 48000);
	key(ENG_T1, false);
	gl_take_end();
	cue_next(1);
	cue_next(1);
	take_all(ENG_FWD);
	for (int b = 0; b < 9000 && (E.lead != E.cue || E.bpm_steps); b++) {
		step();
	}
	CHECK(E.beat_q >> 32 == 28800 && E.gl.st == ENG_GL_PLAY);
	for (int b = 0, edges = 0; b < 2400 && edges < 4; b++) {
		bool was = E.slot[0].cut;

		step();
		if (E.slot[0].cut != was) { /* ticks into the bar at the block of the change */
			int64_t x = (int64_t)((uint64_t)(E.M - ENG_BLOCK) << 32) - E.g0_q;
			int tick = (int)((((x % (int64_t)E.beat_q) + (int64_t)E.beat_q) % (int64_t)E.beat_q) >> 32) * 256 / 28800;
			int beat = (int)(((x - (x % (int64_t)E.beat_q + (int64_t)E.beat_q) % (int64_t)E.beat_q) / (int64_t)E.beat_q % 4 + 4 +
					  E.g0_k) % 4);

			CHECK(beat == (was ? 2 : 1) && tick <= 3);
			edges++;
		}
		CHECK(b < 2399);
	}
	printf("  gesture loop: after a tempo change the cut is still on beats 2 and 3\n");

	/* a ride: the volume of slot 1 down over beats 2-3, a point a 1/16, played back as lines */
	float take[40], d = 0.0f;

	setup(0, 65536);
	gl_take_begin();
	run_to(2 * BAR + 24000);
	for (int i = 0; i < 500; i++) {
		if (i % 4 == 0 && i < 400) {
			fader(0, 1023 - i * 2);
		}
		step();
		if (i % 25 == 0) {
			take[i / 25] = E.slot[0].vol.v;
		}
	}
	CHECK(E.gl.n >= 6 && E.gl.n <= 11 && take[19] < 0.25f && take[0] == 1.0f);
	n0 = E.gl.n;
	gl_take_end();
	for (int bar = 3; bar < 5; bar++) {
		run_to(bar * (int64_t)BAR + 24000);
		for (int i = 0; i < 500; i++) {
			step();
			if (i % 25 == 0 && i >= 50) {
				float x = E.slot[0].vol.v - take[i / 25];

				d = x > d ? x : -x > d ? -x : d;
			}
		}
		CHECK(E.slot[0].wait && E.gl.n == n0); /* the fader waits for a move, as after a layer */
	}
	float ride = d;

	CHECK(d < 0.05f); /* (the take's first 1/16 is the hand's pickup glide, the loop's a line) */
	/* the hand's move takes the volume for the pass; still at the wrap, the lane is back */
	run_to(5 * BAR + 30000);
	for (int i = 0; i < 30; i++) {
		fader(0, 230 + i * 12);
		step();
	}
	CHECK(E.gl.taken == 1u << 4);
	run_to(5 * BAR + 90000);
	CHECK(fabsf(E.slot[0].vol.v - 578.0f / 1023.0f) < 0.01f);
	d = 0.0f;
	while (E.M < 6 * BAR + 60000) { /* (the loop's first point is far from where the hand left it: no step, 3 % a block) */
		float was = E.slot[0].vol.v;

		step();
		d = fabsf(E.slot[0].vol.v - was) > d ? fabsf(E.slot[0].vol.v - was) : d;
	}
	CHECK(!E.gl.taken && fabsf(E.slot[0].vol.v - take[15]) < 0.05f && d <= 0.0301f);
	printf("  gesture loop: a ride of 100 fader reads kept as %u points, replayed within %.3f\n", n0,
	       (double)ride);

	/* a macro ride and a punch (Function held in the take): the loop plays both with Function up,
	 * a Function tap of the hand ends neither; the hand's punch on the loop's: its own, not inverted
	 */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_PUNCH;
	gl_take_begin();
	key(ENG_FN, true);
	run_to(2 * BAR + 12000);
	for (int i = 0; i < 100; i++) {
		fader(0, 1023 - i * 11 < 0 ? 0 : 1023 - i * 11); /* macro 1: from the top to the bottom */
		step();
	}
	CHECK(E.slot[0].mac.v == 0.0f);
	run_to(2 * BAR + 46000);
	key(ENG_T2, true); /* punch slot 2 in on beat 3 (the next 1/16), out on beat 4 */
	run_to(2 * BAR + 70000);
	CHECK(E.slot[1].mac.v == 1.0f);
	key(ENG_T2, false);
	run_to(2 * BAR + 80000);
	key(ENG_FN, false);
	CHECK(E.slot[1].mac.v == 0.0f);
	gl_take_end();
	n0 = E.gl.n;
	for (int bar = 3; bar < 5; bar++) {
		run_to(bar * (int64_t)BAR + 18500);
		CHECK(E.slot[0].mac.v > 0.2f && E.slot[0].mout && E.slot[1].mac.v == 0.0f);
		run_to(bar * (int64_t)BAR + 44000);
		CHECK(E.slot[0].mac.v == 0.0f && !E.slot[0].mout && E.slot[1].mac.v == 0.0f);
		run_to(bar * (int64_t)BAR + 60000);
		tap(ENG_FN); /* the hand's Function: the loop's punch holds */
		CHECK(E.slot[1].mac.v == 1.0f && E.slot[1].mout);
		run_to(bar * (int64_t)BAR + 76000);
		CHECK(E.slot[1].mac.v == 0.0f && E.gl.n == n0 && !E.gl.taken);
	}
	run_to(5 * BAR + 60000);
	key(ENG_FN, true);
	step();
	key(ENG_T2, true);
	run(70);
	CHECK(E.slot[1].mac.v == 1.0f && (E.gl.taken >> 13 & 1u) && !E.gl.held);
	run_to(5 * BAR + 80000);
	CHECK(E.slot[1].mac.v == 1.0f); /* the loop's release is out: the hand holds it */
	key(ENG_T2, false);
	key(ENG_FN, false);
	run(70);
	CHECK(E.slot[1].mac.v == 0.0f);
	run_to(6 * BAR + 60000);
	CHECK(E.slot[1].mac.v == 1.0f && E.gl.held == 1u << 13);
	gl_tap(ENG_RWD); /* dropped inside the punch: it lets go */
	run(70);
	CHECK(E.gl.st == ENG_GL_OFF && E.slot[1].mac.v == 0.0f);

	/* a punch still held when the take closes ends with the loop */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_PUNCH;
	gl_take_begin();
	run_to(2 * BAR + 30000);
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_END);
	run_to(2 * BAR + 60000);
	key(ENG_FN, true);
	step();
	key(ENG_T3, true);
	run_to(2 * BAR + 80000);
	CHECK(E.gl.n == 1 && E.gl.held == 1u << 14);
	run_to(3 * BAR + 192);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.n == 2 && (E.gl.taken >> 14 & 1u));
	key(ENG_T3, false);
	key(ENG_FN, false);
	run_to(4 * BAR + 70000);
	CHECK(E.slot[2].mac.v == 1.0f);
	run_to(5 * BAR + 9600);
	CHECK(E.slot[2].mac.v == 0.0f);
	printf("  gesture loop: a macro ride and a punch replay with Function up; a held punch ends with the loop\n");

	/* a roll pad: its 1/8 loop over beat 3 of every pass, the song slipping on after it */
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_ROLL;
	gl_take_begin();
	int64_t s0 = E.tl[0].S - E.M;
	int8_t e0 = E.loop_e;

	run_to(2 * BAR + 46000);
	key(ENG_FN, true);
	step();
	key(ENG_T2, true);
	run_to(2 * BAR + 70000);
	CHECK(E.loop_on && E.pad.key == 2);
	key(ENG_T2, false);
	key(ENG_FN, false);
	run(3);
	CHECK(!E.loop_on && E.tl[0].S - E.M == s0 && E.gl.n == 2);
	gl_take_end();
	for (int bar = 3; bar < 5; bar++) {
		run_to(bar * (int64_t)BAR + 44000);
		CHECK(!E.loop_on && E.tl[0].S - E.M == s0);
		run_to(bar * (int64_t)BAR + 60000);
		CHECK(E.loop_on && E.loop_e == -1 && E.tl[0].lz - E.tl[0].la == 12000);
		CHECK(E.tl[0].la - s0 == bar * (int64_t)BAR + 48000); /* from the grid point, to the frame */
		tap(ENG_FN); /* the hand's Function does not end the loop's roll */
		CHECK(E.loop_on);
		run_to(bar * (int64_t)BAR + 76000);
		CHECK(!E.loop_on && E.loop_e == e0 && E.tl[0].S - E.M == s0);
	}
	run_to(5 * BAR + 60000);
	key(ENG_PLAY, true); /* the hand's master loop: the loop's roll lets go, and stays out */
	step();
	CHECK(!E.pad.key && (E.gl.taken >> 17 & 1u) && !E.gl.held);
	run(20);
	key(ENG_PLAY, false);
	run_to(6 * BAR + 60000);
	CHECK(E.loop_on && !E.pad.key); /* latched: the pads keep off it */
	printf("  gesture loop: a roll pad's loop replays from its grid point, the song slips on\n");

	/* a hot cue: the jump replays on its grid point; the songs' place is the loop's too */
	struct eng_song g;

	make_song(0, 120, 0);
	memset(img + 36, 0, 12);
	hc_put(1, 20);
	CHECK(eng_song_parse(img, 0, SLEN, &g) == 0);
	setup(0, 65536);
	E.cfg.pads = ENG_PAD_HCUE;
	gl_take_begin();
	run_to(2 * BAR + 46000);
	key(ENG_FN, true);
	step();
	key(ENG_T1, true);
	run(30);
	key(ENG_T1, false);
	key(ENG_FN, false);
	run_to(2 * BAR + 60000);
	CHECK(E.tl[0].S == 20 * 24000 + 12000 && E.gl.n == 1);
	gl_take_end();
	for (int bar = 3; bar < 6; bar++) {
		run_to(bar * (int64_t)BAR + 46080);
		CHECK(E.tl[0].S == 20 * 24000 + 12000 + 82080);
		run_to(bar * (int64_t)BAR + 60000);
		CHECK(E.tl[0].S == 20 * 24000 + 12000);
	}
	make_song(0, 120, 0);
	printf("  gesture loop: a hot cue jump replays on its grid point\n");

	/* a full take: a nack, once; the release of what is held still fits; it loops what it has */
	setup(0, 65536);
	gl_take_begin();
	n0 = E.nacks;
	for (int i = 0; i < 31; i++) { /* momentary cuts, 2 events each, two tracks at a time */
		key(ENG_T1, true);
		key(ENG_T2, true);
		run(256);
		key(ENG_T1, false);
		key(ENG_T2, false);
		run(2);
	}
	run(40);
	CHECK(E.gl.n == ENG_GL_EV - 8 && E.gl.full && E.nacks == n0 + 1 && !E.gl.held);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.bars == ENG_GL_BARS); /* (closed by itself meanwhile) */
	setup(0, 65536);
	gl_take_begin();
	n0 = E.nacks;
	for (int i = 0; i < 130; i++) {
		key(ENG_T1 + i % 4, true); /* latched cuts: 4 on, 4 off, ... */
		run(2);
		key(ENG_T1 + i % 4, false);
		run(2);
	}
	CHECK(E.gl.full && E.nacks == n0 + 1 && E.gl.n >= ENG_GL_EV - 9 && E.gl.n <= ENG_GL_EV);
	n0 = E.gl.n;
	run_to(3 * BAR + 480);
	gl_tap(ENG_FWD);
	CHECK(E.gl.st == ENG_GL_PLAY);
	run_to(5 * BAR + 480);
	CHECK(E.gl.st == ENG_GL_PLAY && E.gl.n == n0 && E.gl.bar == 0);
	printf("  gesture loop: a full take (%u events) nacks once and loops\n", n0);
}

static void test_chord_walk(void)
{
	static const uint8_t pad[16] = {CH_PAD};

	songs_plain();
	song_chord(0, pad, 0);
	for (int m = ENG_RA_INV; m <= ENG_RA_OCT; m++) {
		setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 0x2545F491u);
		E.cfg.rk_atap = (uint8_t)m;
		chord_start();
		key(ENG_FN, true);
		step();
		key(ENG_T1, true);
		run(20);
		uint8_t v0[4];

		memcpy(v0, E.ch.vo, 4);
		key(ENG_FWD, true);
		step();
		key(ENG_FWD, false);
		step();
		if (m == ENG_RA_OCT) {
			CHECK(E.ch.vo[0] == v0[0] + 12 && E.ch.vo[3] == v0[3] + 12);
		} else {
			CHECK(E.ch.vo[3] == v0[0] + 12 && E.ch.vo[0] == v0[1]);
		}
		key(ENG_RWD, true);
		step();
		key(ENG_RWD, false);
		step();
		CHECK(!memcmp(E.ch.vo, v0, 4) && E.ch.on);
		CHECK(E.ch.dsp.nev > 0 || E.ch.dsp.t[0].stage); /* the sounding chord took it */
		key(ENG_T1, false);
		key(ENG_FN, false);
		run(400);
	}
	printf("  rocker walk: inversion and octave up / down, and back\n");
}

static void test_half(void)
{
	const int lat = 2 * ENG_UP_K; /* output frames */
	uint32_t h = 2166136261u;

	lofi_half = true;
	for (int sh = 1; sh <= 2; sh++) {
		int bad = 0, nhs = 0;

		lofi_sh = sh;
		make_song(0, 120, 0);
		setup(3, 65536);
		faders(1023, 0, 0, 0);
		run(100);
		key(ENG_PLAY, true);
		step();
		key(ENG_PLAY, false);
		for (int b = 1; b < 1500; b++) {
			step();
			nhs += E.hs;
			for (int i = 0; i < ENG_BLOCK; i += 2) {
				int64_t F = (int64_t)b * ENG_BLOCK + i - lat;
				int f = (int)(F >> sh);

				bad += F >= ENG_BLOCK && (out[2 * i] != expect((float)ref[0][0][2 * f]) ||
						  out[2 * i + 1] != expect((float)ref[0][0][2 * f + 1]));
			}
			h = sh == 1 ? hash_out(h) : h;
		}
		CHECK(bad == 0 && nhs == 1499 && E.underruns == 0 && P.bad == 0);
		/* the cost: each voice halved, + the upsampler; at 48 kHz (cfg off) the full table */
		faders(1023, 1023, 1023, 1023);
		run(50);
		int b1 = eng_fx_budget(&E), c1 = eng_fx_cycles(&E);

		E.cfg.half = false;
		int b0 = eng_fx_budget(&E), c0 = eng_fx_cycles(&E);

		E.cfg.half = true;
		int dv = E.cfg.cost[ENG_CY_VDEC], v24 = (90 - dv + 1) / 2 + dv;

		CHECK(eng_hs(&E) == 1 && b1 - b0 == 4 * (90 - v24) && c1 - c0 == E.cfg.cost[ENG_CY_UP]);
		printf("  24 kHz mix (%d kHz stored): even frames exact after %d, a voice 90 -> %d, "
		       "+ upsampler %d\n", 48 >> sh, lat, v24, E.cfg.cost[ENG_CY_UP]);
	}
	/* off tempo: the Hermite path at 2 frames a sample */
	lofi_sh = 1;
	make_song(0, 120, 0);
	setup(0, 60000);
	faders(1023, 1023, 1023, 1023);
	play_from_start();
	double e2 = 0;

	for (int b = 0; b < 1000; b++) {
		step();
		CHECK(E.hs == 1);
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			e2 += (double)out[i] * out[i];
		}
		h = hash_out(h);
	}
	CHECK(E.underruns == 0 && P.bad == 0 && e2 > 0.0);
	printf("  determinism (24 kHz): %08x\n", h);
	/* each effect sounds the same at either rate: latched on slot 1 of the lo-fi mix with knobs
	 * off their rest, the wet's level (output - the dry run) within 2 dB at 24 and 48 kHz
	 */
	static const struct {
		int id;
		uint8_t k[4];
	} fxs[] = {{ENG_FX_F1, {40, 180, 0, 128}}, {ENG_FX_COLOR, {200, 160, 60, 120}},
		   {ENG_FX_VERB, {200, 149, 128, 64}}, {ENG_FX_WAH, {200, 200, 160, 0}},
		   {ENG_FX_SHIFT, {230, 64, 0, 0}}, {ENG_FX_GRAIN, {192, 160, 128, 32}}};
	int worst = 0;

	for (size_t q = 0; q < sizeof(fxs) / sizeof(fxs[0]); q++) {
		double w[2];

		for (int k = 0; k < 2; k++) {
			static int16_t dry[400][2 * ENG_BLOCK];
			double e2w = 0;

			lofi_half = k == 1;
			for (int pass = 0; pass < 2; pass++) {
				make_song(0, 120, 0);
				setup(0, 65536);
				faders(1023, 0, 0, 0);
				play_from_start();
				run(20);
				if (pass) {
					CHECK(eng_fx_latch(&E, fxs[q].id, 0));
					for (int p2 = 0; p2 < 4; p2++) {
						(void)eng_fx_knob(&E, fxs[q].id, p2, fxs[q].k[p2]);
					}
				}
				for (int b = 0; b < 400; b++) {
					step();
					CHECK(E.hs == k);
					for (int i = 0; i < 2 * ENG_BLOCK; i++) {
						if (!pass) {
							dry[b][i] = out[i];
						} else if (b >= 200) {
							double d = (double)out[i] - dry[b][i];

							e2w += d * d;
						}
					}
				}
			}
			w[k] = 10.0 * log10(e2w / (200.0 * 2 * ENG_BLOCK) + 1e-9);
		}
		int dd = (int)(fabs(w[1] - w[0]) * 10.0 + 0.5);

		worst = dd > worst ? dd : worst;
		CHECK(w[0] > 40.0 && dd <= 20);
		printf("  24 kHz fx %d: wet %.1f dB at 48 kHz, %.1f at 24\n", fxs[q].id, w[0], w[1]);
	}
	lofi_half = true;
	/* host time: the same 4-stem lo-fi mix at 48 and at 24 kHz */
	double us[2];

	for (int k = 0; k < 2; k++) {
		lofi_half = k == 1;
		make_song(0, 120, 0);
		setup(0, 65536);
		faders(1023, 1023, 1023, 1023);
		play_from_start();
		run(50);
		struct timespec t0, t1;

		clock_gettime(CLOCK_MONOTONIC, &t0);
		run(3000);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		us[k] = ((double)(t1.tv_sec - t0.tv_sec) * 1e6 + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-3) / 3000.0;
	}
	printf("  cpu 24 kHz: 4 lo-fi stems %.2f us per block at 48 kHz, %.2f at 24 kHz (x %.2f)\n",
	       us[0], us[1], us[1] / us[0]);
	lofi_half = false;
	lofi_sh = 0;
	make_song(0, 120, 0);
}

/* A 24 kHz mix admits an effect at what it costs there (half, rounded up), not at its 48 kHz
 * cost: with room for exactly that it latches and the model stands at the cap; with one cycle
 * less it is refused, and the read-out asks for the cap + 1. The same for the send bus under the
 * echo-verb, a filter's dearer mode, and a chain's split.
 */
static void test_lofi_admission(void)
{
	struct eng_cfg c;
	const int cap = ENG_CPU_FRAME * 85 / 100;

	lofi_sh = 1;
	make_song(0, 120, 0);
	for (int k = 0; k < 4; k++) {
		static const uint8_t cy[4] = {ENG_CY_BREP, ENG_CY_VERB, ENG_CY_FILTER, ENG_CY_MIDS};
		int id = k == 0 ? ENG_FX_BREP : k == 1 ? ENG_FX_VERB : ENG_FX_F1;
		int tgt = k == 1 ? ENG_TGT_SEND : 0;

		for (int tight = 0; tight < 2; tight++) {
			eng_cfg_default(&c);
			c.half = true;
			setup_cfg(0, &c);
			play_from_start();
			faders(1023, 1023, 1023, 1023);
			run(200);
			if (k == 3) {
				CHECK(eng_fx_latch(&E, ENG_FX_F1, 0));
			}
			int full = E.cfg.cost[cy[k]] + (k == 1 ? E.cfg.cost[ENG_CY_SEND] : 0) -
				   (k == 3 ? E.cfg.cost[ENG_CY_FILTER] : 0);
			int at24 = (E.cfg.cost[cy[k]] + 1) / 2 + (k == 1 ? (E.cfg.cost[ENG_CY_SEND] + 1) / 2 : 0) -
				   (k == 3 ? (E.cfg.cost[ENG_CY_FILTER] + 1) / 2 : 0);

			CHECK(eng_hs(&E) == 1 && at24 < full);
			if (!k && !tight) {
				printf("  24 kHz mix, the default table: four stems %d of %d, the beat repeat %d at 48 kHz, %d here\n",
				       model_now(), cap, full, at24);
			}
			/* room for exactly its cost at this rate (tight: one cycle less) */
			E.cfg.cost[ENG_CY_OVERHEAD] += eng_fx_budget(&E) - eng_fx_cycles(&E) - at24 + tight;
			bool ok = k == 3 ? eng_fx_knob(&E, ENG_FX_F1, 4, FX_MIDS) : eng_fx_latch(&E, id, tgt);

			CHECK(ok == !tight && model_now() == (tight ? cap + 1 - at24 : cap));
			CHECK(tight ? E.nk.why == ENG_NK_CPU && E.nk.ask == cap + 1 : E.nacks == 0);
		}
	}
	lofi_sh = 0;
	make_songs();
	printf("  24 kHz mix: an effect, the send bus and a dearer filter mode are admitted at their cost at that rate\n");
}

/* U1 (0.16.0), 4 lo-fi stems, then the brake: the per-voice brake measured 787 + 519
 * of 1,333 cycles a frame and the device reset; 0.16.1 refused it. On the master bus every style
 * fits there on the measured table (all three admitted next to 4 playing stems),
 * and each: the model within the budget while it runs; silent at the stop (the last 100
 * blocks of the hold all zero); no click going in or landing (no step over the music's own
 * largest, x 1.5 + 600); its state finite; it lands on the timelines.
 */
static int max_step(int16_t *last)
{
	int m = 0;

	for (int i = 0; i < ENG_BLOCK; i++) {
		for (int c = 0; c < 2; c++) {
			int d = out[2 * i + c] - last[c];

			d = d < 0 ? -d : d;
			m = d > m ? d : m;
			last[c] = out[2 * i + c];
		}
	}
	return m;
}

static void brake_style(int st)
{
	static const char *nm[] = {"tape", "crush", "wash"};
	int16_t last[2] = {0, 0};
	int mus = 0, edge = 0, room = 1 << 30;
	bool quiet = true;

	lofi_sh = 1;
	make_song(0, 120, 0);
	setup_cap(1);
	E.cfg.brake = (uint8_t)st;
	play_from_start();
	for (int b = 0; b < 1000; b++) {
		step();
		int m = max_step(last);

		mus = b > 100 && m > mus ? m : mus;
	}
	key(ENG_FN, true);
	step();
	(void)max_step(last);
	uint32_t nk = E.nacks;

	brk_press();
	for (int b = 0; b < 700; b++) { /* the stop (2 beats: 500 blocks), then held */
		step();
		int m = max_step(last);

		edge = b < 4 && m > edge ? m : edge;
		room = eng_fx_budget(&E) - eng_fx_cycles(&E) < room ? eng_fx_budget(&E) - eng_fx_cycles(&E) : room;
		for (int i = 0; b >= 600 && i < 2 * ENG_BLOCK; i++) {
			quiet &= out[i] == 0;
		}
		CHECK(isfinite(E.brk.lp) && isfinite(E.tape_v));
	}
	CHECK(E.tape && E.brk.st == st && E.nacks == nk && E.tape_v == 0.0f);
	CHECK(room >= 0 && quiet);
	key(ENG_RWD, false);
	for (int b = 0; b < 400 && E.tape; b++) {
		step();
		(void)max_step(last); /* the way back: crush steps on purpose */
	}
	CHECK(!E.tape);
	for (int b = 0; b < 4; b++) { /* the landing */
		step();
		int m = max_step(last);

		edge = m > edge ? m : edge;
	}
	CHECK(edge <= mus * 3 / 2 + 600);
	key(ENG_FN, false);
	run(200);
	CHECK(E.underruns == 0 && P.bad == 0);
	printf("  brake %s, 4 lo-fi stems: admitted, %d cycles/frame to spare at the worst, silent at "
	       "the stop, steps %d (music %d)\n", nm[st], room, edge, mus);
	lofi_sh = 0;
	make_song(0, 120, 0);
}

static void test_lofi_brake(void)
{
	for (int st = 0; st < ENG_BRAKE_N; st++) {
		brake_style(st);
	}
	/* an unknown style (a newer record's) plays tape */
	lofi_sh = 1;
	make_song(0, 120, 0);
	setup_cap(1);
	E.cfg.brake = 9;
	play_from_start();
	run(200);
	key(ENG_FN, true);
	step();
	brk_press();
	run(5);
	CHECK(E.tape && E.brk.st == ENG_BRAKE_TAPE);
	key(ENG_RWD, false);
	key(ENG_FN, false);
	run(400);
	CHECK(!E.tape);
	lofi_sh = 0;
	make_song(0, 120, 0);
}

/* The app's guard trigger (eng_guard_step, cycles a block): U1's single peaks of 1,300 a frame
 * and 1,500 in a mean of ~950 (the eMMC, interrupts) fire nothing; a sustained 1,250 fires, then waits 10
 * blocks before firing again.
 */
static void test_guard_trigger(void)
{
	struct eng_guard g = {0};
	int fired = 0;

	for (int b = 0; b < 5000; b++) {
		uint32_t f = b % 3 == 0 ? 1300 : b % 7 == 0 ? 1500 : 650; /* a peak every 3rd block */

		fired += eng_guard_step(&g, f * ENG_BLOCK);
	}
	CHECK(fired == 0);
	memset(&g, 0, sizeof(g));
	int first = -1;

	for (int b = 0; b < 100; b++) {
		if (eng_guard_step(&g, 1250u * ENG_BLOCK)) {
			fired++;
			first = first < 0 ? b : first;
		}
	}
	CHECK(first == ENG_GUARD_N - 1 && fired == 1 + (100 - ENG_GUARD_N) / 11);
	printf("  cpu guard trigger: single peaks of 1,300-1,500 (mean ~950) fire nothing; a sustained "
	       "1,250 fires after %d blocks, %d times in 100\n", first + 1, fired);
}

/* The CPU guard with no effect or chord to fade: the brake lands at once, so an overload the
 * model let through cannot starve the device.
 */
static void test_guard_tape(void)
{
	setup(1, 65536);
	play_from_start();
	run(1000);
	key(ENG_FN, true);
	step();
	brk_press();
	run(50);
	CHECK(E.tape);
	uint32_t f = E.cpu_fades;

	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(!E.tape && E.cpu_fades == f + 1);
	for (int n = 0; n < ENG_VOICES; n++) {
		CHECK(!E.voice[n].det);
	}
	key(ENG_RWD, false);
	key(ENG_FN, false);
	run(200);
	CHECK(!E.tape && E.underruns == 0 && P.bad == 0);
	tape_normal("after the guard");
}

/* Sustained overload with nothing left to fade (two guard events with nothing, 250 ms apart
 * at most): the least-done crossfade's incoming stem fades out (its fader inert), then a slot
 * is cut; each with the double flash. One such event alone takes nothing.
 */
static void test_guard_voices(void)
{
	setup(1, 65536);
	play_from_start();
	cue_next(1);
	key(ENG_FWD, true);
	step();
	fader(0, 0);
	run(3);
	fader(0, 500);
	run(20);
	struct eng_slot *s = &E.slot[0];
	uint32_t n = E.nacks, f = E.cpu_fades;

	CHECK(s->vb >= 0 && !E.voice[s->vb].hold && s->x.v > 0.4f);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(2);
	CHECK(s->vb >= 0 && E.nacks == n && E.cpu_fades == f); /* one: not yet */
	run(200);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU}); /* 400 ms later: a new count */
	run(2);
	CHECK(s->vb >= 0 && E.nacks == n);
	run(20);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU}); /* sustained: the crossfade goes */
	run(30);
	CHECK(s->vb < 0 && s->xdead && E.nacks == n + 1 && E.cpu_fades == f + 1 && voices_used() == 4);
	fader(0, 1000); /* inert until the next mix-in */
	run(10);
	CHECK(s->vb < 0);
	key(ENG_FWD, false);
	step();
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
	run(20);
	eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU}); /* no crossfade: slot 4 is cut */
	run(20);
	CHECK(E.slot[3].cut && !E.slot[2].cut && E.nacks == n + 2 && E.cpu_fades == f + 2);
	printf("  guard on the voices: a crossfade's incoming stem, then a cut, only when sustained\n");
}

/* A slot the guard cut comes back by itself, 1 s after the guard's last event, without a
 * flash (through 0.23.0 it stayed cut until its Track was tapped: "everything muted"); a slot
 * whose Track the hand pressed meanwhile stays as the hand left it.
 */
static void test_guard_back(void)
{
	for (int hand = 0; hand < 2; hand++) {
		setup(1, 65536);
		play_from_start();
		run(1000);
		uint32_t n = E.nacks;

		for (int i = 0; i < 4; i++) { /* sustained, nothing to fade: slots 4 and 3 are cut */
			eng_post_input(&E, (struct eng_ev){.type = ENG_EV_CPU});
			run(20);
		}
		CHECK(E.slot[3].cut && E.slot[2].cut && !E.slot[1].cut && E.nacks == n + 2);
		if (hand) { /* slot 4: un-cut and cut again by hand */
			tap(ENG_T4);
			tap(ENG_T4);
			CHECK(E.slot[3].cut);
		}
		run(ENG_MS(1000) - 40);
		CHECK(E.slot[2].cut); /* not before a second without an event */
		run(40);
		CHECK(!E.slot[2].cut && E.slot[2].mute.tgt == 1.0f && E.slot[3].cut);
		run(ENG_MS(1000) + 2); /* one a second */
		CHECK(!E.slot[2].cut && E.slot[3].cut == !!hand && E.nacks == n + 2 && E.underruns == 0);
	}
	printf("  guard cuts return by themselves, a slot a second; the hand's cut stays\n");
}

/* Late audio (an I2S write error) sheds only as the 3rd within 1 s, then counts again. */
static void test_late_step(void)
{
	struct eng_late l = {0};

	CHECK(!eng_late_step(&l, 100) && !eng_late_step(&l, 400));
	CHECK(eng_late_step(&l, 1100)); /* 3 in 1 s */
	CHECK(!eng_late_step(&l, 1200) && !eng_late_step(&l, 1300));
	CHECK(!eng_late_step(&l, 2400)); /* 1200 -> 2400: 1.2 s */
	CHECK(!eng_late_step(&l, 2500)); /* 1300, 2400, 2500: 1.2 s */
	CHECK(eng_late_step(&l, 2600)); /* 2400, 2500, 2600 */
	CHECK(!eng_late_step(&l, 10000) && !eng_late_step(&l, 20000) && !eng_late_step(&l, 30000));
	CHECK(!eng_late_step(&l, 0xFFFFFF00u) && !eng_late_step(&l, 0xFFFFFFF0u));
	CHECK(eng_late_step(&l, 0x100u)); /* across the ms counter's wrap */
	printf("  late audio sheds on the 3rd late stream within 1 s, not the 1st\n");
}

/* ---- phase 7: the set record, the set list, scenes ---- */

static struct eng_item sit[24];

static uint32_t song_uid(int i)
{
	const uint8_t *h = img + (size_t)i * SLEN * 512;

	return (uint32_t)h[508] | (uint32_t)h[509] << 8 | (uint32_t)h[510] << 16 | (uint32_t)h[511] << 24;
}

/* Scene k in the set area: per slot song (-1 keep, -2 a song that is gone), stem, flags, macro. */
static void scene_make(int k, const int *song, const int *stem, const uint8_t *fl,
		       const uint8_t *mac, uint32_t bpm, uint8_t lead, uint8_t loop, uint8_t lmask,
		       const uint8_t *lanes, const uint8_t *chains)
{
	uint8_t *b = img + 512 * (size_t)(SETB - LBA0 + ENG_SET_SCENES + k);

	memset(b, 0, 512);
	memcpy(b, "SP1LSCN1", 8);
	for (int n = 0; n < 4; n++) {
		uint8_t *p = b + 8 + 16 * n;
		int s = song[n];

		le32(p, s >= 0 ? song_uid(s) : s == -2 ? 0xDEADBEEFu : 0);
		le32(p + 4, s >= 0 ? LBA(s) : s == -2 ? LBA(0) : 0);
		le32(p + 8, s >= 0 ? items[s].blocks : s == -2 ? items[0].blocks : 0); /* (a baked song: its own extent) */
		p[12] = (uint8_t)stem[n];
		p[13] = (uint8_t)(fl ? fl[n] : 0) | (s == -1 ? ENG_SF_KEEP : 0) |
			(chains && s >= 0 ? ENG_SF_CHAIN : 0);
		p[14] = mac ? mac[n] : 0;
	}
	le32(b + 72, bpm);
	b[76] = lead;
	b[77] = loop;
	b[78] = lmask;
	if (chains) {
		memcpy(b + 80, chains, 4 * 48);
	}
	if (lanes) {
		memcpy(b + 272, lanes, 4 * ENG_LANE_REC);
	}
	le32(b + 508, eng_crc32(b, 508));
}

/* The set list: song 0, then scenes 0 .. n - 1. */
static void scene_list(int n)
{
	sit[0] = (struct eng_item){.lba = LBA(0), .blocks = SLEN};
	for (int k = 0; k < n; k++) {
		sit[1 + k] = (struct eng_item){.lba = SETB + ENG_SET_SCENES + k, .blocks = 1,
					       .kind = ENG_IT_SCENE};
	}
	eng_set_list(&E, sit, (uint16_t)(1 + n), 0);
}

/* A fwd tap: the next item; waits until a cued scene and its songs' headers are read. */
static void cue_scene(void)
{
	key(ENG_FWD, true);
	run(3);
	key(ENG_FWD, false);
	step();
	for (int i = 0; i < 500; i++) {
		bool busy = E.scn.st == 1;

		for (int n = 0; n < 4; n++) {
			busy |= E.scn.st == 2 && E.scn.s[n].tl == -2;
		}
		if (!busy) {
			break;
		}
		step();
	}
}

static int slot_song(int n)
{
	int v = E.slot[n].va;

	return v < 0 ? -1 : (int)((E.tl[E.voice[v].tl].song.lba - LBA0) / SLEN);
}

/* Settings, project tempo: the record's values replace the device's; 0 keeps them; the
 * project tempo is the master, a lead change and a scene's bpm do not move it.
 */
static void test_set_settings(void)
{
	setup(1, 65536);
	memset(setrec, 0, sizeof(setrec));
	eng_lanes_set(&E, set_seal()); /* all 0: the device's own */
	CHECK(E.cfg.snap_on && E.cfg.snap_grid == ENG_G16 && E.cfg.late_ms == 30 &&
	      E.cfg.pickup_hint && E.cfg.chord_src == ENG_SRC_SONG &&
	      E.cfg.rocker_hold == ENG_HOLD_CHORDS && !E.cfg.grain_mono && E.proj == 0 &&
	      E.bpm == 120u << 16 && !E.cfg.mrec);
	setrec[89] = 1; /* master record on, then off again */
	eng_lanes_set(&E, set_seal());
	CHECK(E.cfg.mrec);
	setrec[89] = 2;
	eng_lanes_set(&E, set_seal());
	CHECK(!E.cfg.mrec);
	setrec[89] = 0;
	setrec[74] = 2;
	setrec[75] = 1 + ENG_G8T;
	setrec[76] = 12;
	setrec[77] = 1 + ENG_HOLD_ARP;
	setrec[78] = 1 + ENG_SRC_TOUCH;
	setrec[79] = 2;
	le32(setrec + 80, 110u << 16);
	setrec[84] = 2;
	eng_lanes_set(&E, set_seal());
	CHECK(!E.cfg.snap_on && E.cfg.snap_grid == ENG_G8T && E.cfg.late_ms == 12 &&
	      !E.cfg.pickup_hint && E.cfg.chord_src == ENG_SRC_TOUCH &&
	      E.cfg.rocker_hold == ENG_HOLD_ARP && E.cfg.grain_mono && E.proj == 110u << 16);
	CHECK(E.bpm == 110u << 16); /* the master at once */
	/* a lead change (song 2 at 100 BPM taken) keeps the project tempo */
	setrec[74] = 3; /* loose snap, the swing (168: 1 = straight .. 5 = 4/12 of a step) */
	setrec[168] = 5;
	eng_lanes_set(&E, set_seal());
	CHECK(E.cfg.snap_on == ENG_SNAP_LOOSE && E.cfg.swing == 4);
	setrec[168] = 6; /* unknown: kept */
	eng_lanes_set(&E, set_seal());
	CHECK(E.cfg.swing == 4);
	setrec[168] = 1;
	eng_lanes_set(&E, set_seal());
	CHECK(E.cfg.swing == 0);
	setrec[74] = 1;
	setrec[168] = 0;
	eng_lanes_set(&E, set_seal());
	CHECK(E.cfg.snap_on == ENG_SNAP_FULL);
	setrec[74] = 0;
	eng_lanes_set(&E, set_seal());
	play_from_start();
	run(500);
	cue_next(1);
	cue_next(1);
	CHECK(E.cue >= 0 && E.tl[E.cue].song.lba == LBA(2));
	take_all(ENG_FWD);
	run(6000);
	CHECK(E.lead >= 0 && E.tl[E.lead].song.lba == LBA(2) && E.bpm == 110u << 16);
	/* a scene's bpm under it: ignored */
	static const int song[4] = {0, 0, 0, 0}, stem[4] = {0, 1, 2, 3};

	scene_make(0, song, stem, NULL, NULL, 90u << 16, 0, 0, 0, NULL, NULL);
	scene_list(1);
	cue_scene();
	take_all(ENG_FWD);
	run(3000);
	CHECK(slot_song(0) == 0 && E.tap_bpm == 0 && E.bpm == 110u << 16);
}

/* 16 scenes + 8 shapes: each recall puts every slot on its scene's song and stem (stopped: at
 * once; playing: on the next bar), its lane override is the saved shape, its macro position
 * and reverse / half speed apply; no volume moves.
 */
static void test_scenes(void)
{
	uint8_t shape[8][8], lanes[4 * ENG_LANE_REC];

	setup(0, 65536);
	E.capacity = 2000; /* 8 voices, song 2 at 1.2x: no read refusals here */
	for (int s = 0; s < 8; s++) {
		for (int i = 0; i < 4; i++) {
			shape[s][i] = (uint8_t)(31 * s + 50 * i);
		}
		shape[s][4] = (uint8_t)(s * 36);
		shape[s][5] = (uint8_t)(s & 7);
	}
	for (int k = 0; k < 16; k++) {
		int song[4], stem[4];
		uint8_t fl[4] = {0}, mac[4];
		const uint8_t *sh = shape[k % 8];

		for (int n = 0; n < 4; n++) {
			song[n] = (k + n) % 3;
			stem[n] = (k + 2 * n) % 4;
			mac[n] = (uint8_t)((k + n) % 5); /* inside the bottom zone: nothing engages */
		}
		fl[k % 4] = ENG_SF_HALF;
		memset(lanes, 0, sizeof(lanes));
		memcpy(lanes + ENG_LANE_REC * (k % 4),
		       LANE(ENG_LS_SHAPE, sh[5], 2, ENG_LB_VOL, (uint8_t)(k % 4), 0, 0, sh[0], sh[1],
			    sh[2], sh[3], sh[4], 0, 0, 0),
		       ENG_LANE_REC);
		scene_make(k, song, stem, fl, mac, 0, 255, 0, (uint8_t)(1u << (k % 4)), lanes, NULL);
	}
	scene_list(16);
	faders(1023, 700, 400, 100);
	run(300);
	float vol[4];

	for (int n = 0; n < 4; n++) {
		vol[n] = E.slot[n].vol.tgt;
	}
	int ok = 0;

	for (int k = 0; k < 16; k++) {
		cue_scene();
		CHECK(E.cue_idx == 1 + k && E.scn.st == 2 && E.scn.item == 1 + k);
		take_all(ENG_FWD);
		run(20);
		bool good = true;

		for (int n = 0; n < 4; n++) {
			int v = E.slot[n].va;

			good &= slot_song(n) == (k + n) % 3 && E.voice[v].stem == (k + 2 * n) % 4 &&
				E.slot[n].half == (n == k % 4) && E.slot[n].vol.tgt == vol[n] &&
				E.slot[n].mac.tgt == (float)((k + n) % 5) * (1.0f / 255.0f);
		}
		const uint8_t *r = E.lane[k % 4].rec, *sh = shape[k % 8];

		good &= E.lane[k % 4].on && !memcmp(r + 7, sh, 5) && r[1] == sh[5];
		ok += good;
	}
	CHECK(ok == 16);
	printf("  scenes: %d of 16 recalled (song, stem, half speed, macro, lane shape; volumes kept)\n", ok);
	/* playing: the slots roll to the scene one a bar from the next bar */
	play_from_start();
	for (int n = 0; n < 4; n++) {
		vol[n] = E.slot[n].vol.tgt; /* play_from_start's faders */
	}
	run(1300); /* inside bar 2 (bar = 96,000 frames at 120 BPM) */
	E.cue_idx = 0;
	cue_scene();
	take_all(ENG_FWD);
	int fired[5] = {0};

	for (int b = 1; b <= 4; b++) { /* bars 2 .. 5: switches sounding after each bar line */
		bool early = false;

		while (E.M + ENG_BLOCK <= (b + 1) * 96000) {
			step();
			for (int n = 0; n < 4; n++) {
				early |= E.slot[n].vb >= 0 && !E.voice[E.slot[n].vb].hold &&
					 E.M < (b + 1) * 96000 && E.M >= b * 96000 + 24000 + ENG_BLOCK;
			}
		}
		step();
		for (int n = 0; n < 4; n++) {
			fired[b] += E.slot[n].vb >= 0 && !E.voice[E.slot[n].vb].hold;
		}
		CHECK(!early);
	}
	run(13000);
	bool all = true;

	for (int n = 0; n < 4; n++) {
		all &= slot_song(n) == n % 3 && E.voice[E.slot[n].va].stem == (2 * n) % 4 &&
		       E.slot[n].vol.tgt == vol[n];
	}
	CHECK(fired[1] == 1 && fired[2] == 1 && fired[3] == 1 && fired[4] == 1 && all);
}

/* A scene with 4 differing sources over the read budget: refused (nack), nothing changes: the
 * same samples as no take at all.
 */
static uint32_t scene_refusal_run(bool refused, uint32_t *nacks)
{
	struct eng_cfg c;
	static const int other[4] = {1, 1, 1, 1}, stem[4] = {0, 1, 2, 3};
	uint32_t h = 2166136261u;

	eng_cfg_default(&c);
	c.cost[ENG_CY_OVERHEAD] = ENG_CPU_FRAME * c.budget_pct / 100 - 1060;
	c.cost[ENG_CY_VOICE] = c.cost[ENG_CY_RESAMPLE] = c.cost[ENG_CY_XFADE] = c.cost[ENG_CY_CUT] = 90;
	c.rd_req_us = c.rd_blk_us = 0;
	c.capacity = 700; /* 4 voices fit (380 of 420 blk/s), 8 do not */
	setup_cfg(0, &c);
	scene_make(0, other, stem, NULL, NULL, 0, 255, 0, 0, NULL, NULL);
	scene_list(1);
	play_from_start();
	run(600);
	cue_scene();
	int pend = E.npend, used = voices_used();

	if (refused) {
		take_all(ENG_FWD);
	} else {
		run(4); /* the same blocks, no take */
	}
	CHECK(E.npend == pend && voices_used() == used);
	for (int b = 0; b < 2500; b++) {
		step();
		h = hash_out(h);
	}
	*nacks = E.nacks;
	return h;
}

static void test_scene_refused(void)
{
	uint32_t na, nb, a = scene_refusal_run(true, &na), b = scene_refusal_run(false, &nb);

	CHECK(a == b && na == nb + 1);
	for (int n = 0; n < 4; n++) {
		CHECK(slot_song(n) == 0);
	}
}

/* A scene taken while a song speed's step waits for its beat is counted where the step lands:
 * its reads fit at x 1 (4 voices and a step's old one: 475 of 540 blk/s) and not a fourth up
 * (633), so the take is refused in the wait; with no step on its way it is taken.
 */
static void test_scene_step_wait(void)
{
	static const int other[4] = {1, 1, 1, 1}, stem[4] = {0, 1, 2, 3};

	for (int tap = 0; tap < 2; tap++) {
		struct eng_cfg c;

		eng_cfg_default(&c);
		c.cost[ENG_CY_OVERHEAD] = ENG_CPU_FRAME * c.budget_pct / 100 - 1060;
		c.cost[ENG_CY_VOICE] = c.cost[ENG_CY_RESAMPLE] = c.cost[ENG_CY_XFADE] = c.cost[ENG_CY_CUT] = 90;
		c.rd_req_us = c.rd_blk_us = 0;
		c.capacity = 900;
		c.pads = ENG_PAD_ROLL; /* (a chord set's rocker is the chords') */
		setup_cfg(0, &c);
		scene_make(0, other, stem, NULL, NULL, 0, 255, 0, 0, NULL, NULL);
		scene_list(1);
		play_from_start();
		run(600);
		cue_scene();
		for (int b = 0; b < 400 && (((int64_t)E.M << 32) - E.g0_q) % (int64_t)E.beat_q > (int64_t)ENG_BLOCK << 32; b++) {
			step();
		}
		if (tap) {
			fn_to(true);
			bk_tap(ENG_FWD);
			fn_to(false);
		}
		int pend = E.npend;

		CHECK((E.bpm_steps != 0) == (tap == 1) && E.nacks == 0);
		take_all(ENG_FWD);
		if (tap) {
			CHECK(E.npend == pend && E.nacks == 1 && E.nk.why == ENG_NK_READ);
		} else {
			CHECK(E.npend > pend && E.nacks == 0);
		}
	}
}

/* A song's uid is its header's crc32 (each song its own): a scene slot whose uid is another
 * song's keeps what plays; the uid every song had before 0.18.0 (the CRC residue) matches any.
 */
static void test_song_uid(void)
{
	int song[4] = {1, 2, 1, 2}, stem[4] = {0, 1, 2, 3};
	uint8_t *b = img + 512 * (size_t)(SETB - LBA0 + ENG_SET_SCENES);
	struct eng_song s;

	CHECK(song_uid(0) != song_uid(1) && song_uid(1) != song_uid(2) && song_uid(0) != song_uid(2));
	CHECK(eng_crc32(img, 512) == ENG_UID_OLD && eng_crc32(img + SLEN * 512, 512) == ENG_UID_OLD);
	CHECK(eng_song_parse(img + SLEN * 512, LBA(1), SLEN, &s) == 0 && s.uid == song_uid(1));
	setup(0, 65536);
	E.capacity = 2000;
	scene_make(0, song, stem, NULL, NULL, 0, 255, 0, 0, NULL, NULL);
	le32(b + 8, song_uid(2));       /* slot 0: song 1's extent, song 2's uid */
	le32(b + 8 + 16, ENG_UID_OLD);  /* slot 1: a set written before 0.18.0 */
	le32(b + 508, eng_crc32(b, 508));
	scene_list(1);
	faders(1023, 1023, 1023, 1023);
	run(300);
	cue_scene();
	take_all(ENG_FWD);
	run(20);
	CHECK(slot_song(0) == 0 && slot_song(1) == 2 && slot_song(2) == 1 && slot_song(3) == 2);
	printf("  song uid: 3 songs, 3 uids; another song's uid refused, the old uid accepted\n");
}

/* Scene state: a chain override loads when the new stem takes the slot, an empty / missing
 * song keeps what plays, reverse, the master loop, the lead and the scene's bpm (no project
 * tempo).
 */
static void test_scene_state(void)
{
	static const int song[4] = {1, -2, 1, -1}, stem[4] = {3, 0, 0, 0};
	static const uint8_t fl[4] = {ENG_SF_REV, 0, 0, 0}, mac[4] = {0, 0, 0, 0};
	uint8_t chains[4 * 48] = {0};

	setup(0, 65536);
	rec_make(chains, 2, 1, 0, 0, 1, 0, 0, 255);
	scene_make(0, song, stem, fl, mac, 126u << 16, 2, 7 + 1, 0, NULL, chains);
	scene_list(1);
	play_from_start();
	run(600);
	cue_scene();
	CHECK(E.scn.s[1].tl == -3 && E.scn.s[3].tl == -1 && E.scn.s[0].tl >= 0);
	take_all(ENG_FWD);
	run_to(4 * 96000); /* slots 0 and 2 roll on bars 1 and 2, 1-beat crossfades */
	/* (the scene's reverse on a song that comes in under a bar in: no bars before it to loop, so the slot plays forward, the flash) */
	CHECK(slot_song(0) == 1 && E.voice[E.slot[0].va].stem == 3 && !E.slot[0].rev && E.voice[E.slot[0].va].dir == 1);
	CHECK(E.nacks == 1 && E.nk.why == ENG_NK_RANGE);
	CHECK(!E.slot[1].cut && slot_song(1) == 0 && !E.slot[3].cut && slot_song(3) == 0);
	CHECK(E.slot[0].ntype[0] == 2 && E.slot[0].ntype[1] == 1); /* the override: color > filter */
	CHECK(E.slot[2].ntype[0] == 1 && E.slot[2].ntype[1] == 2); /* the stem's own (default) */
	CHECK(E.loop_on && E.loop_e == 1 && E.tap_bpm == 126u << 16 && E.lead >= 0 &&
	      E.tl[E.lead].song.lba == LBA(1));
	CHECK(E.scn.pend == 0);
}

/* The set's scene transition (set byte 91): all on the bar = every slot's 1-beat crossfade
 * from the same bar line; cut = every slot on its new source at that bar line, no crossfade.
 * Nothing sounds before the bar.
 */
static void test_scene_take_modes(void)
{
	static const int song[4] = {1, 1, 1, 1}, stem[4] = {0, 1, 2, 3};

	for (uint8_t m = 2; m <= 3; m++) {
		setup(0, 65536);
		E.capacity = 2000;
		memset(setrec, 0, sizeof(setrec));
		setrec[91] = m;
		eng_lanes_set(&E, set_seal());
		CHECK(E.cfg.scene_take == m - 1);
		scene_make(0, song, stem, NULL, NULL, 0, 255, 0, 0, NULL, NULL);
		scene_list(1);
		play_from_start();
		run(1300); /* inside bar 2 (96,000 frames a bar at 120 BPM) */
		cue_scene();
		take_all(ENG_FWD);
		int early = 0, sounding = 0, on = 0;

		while (E.M + ENG_BLOCK <= 2 * 96000) {
			step();
			for (int n = 0; n < 4; n++) {
				early += E.slot[n].vb >= 0 && !E.voice[E.slot[n].vb].hold;
			}
		}
		step();
		for (int n = 0; n < 4; n++) {
			sounding += E.slot[n].vb >= 0 && !E.voice[E.slot[n].vb].hold &&
				    E.slot[n].xlen == 24000u; /* 1 beat */
			on += slot_song(n) == 1 && E.slot[n].vb < 0;
		}
		CHECK(!early && (m == 2 ? sounding == 4 : on == 4));
		run(13000);
		on = 0;
		for (int n = 0; n < 4; n++) {
			on += slot_song(n) == 1 && E.voice[E.slot[n].va].stem == n;
		}
		CHECK(on == 4 && E.roll == 0);
		printf("  scene take %s: 4 slots on one bar\n", m == 2 ? "all on the bar" : "cut");
	}
}

/* A scene un-reverses a slot it leaves on its stem: back where the song is, on the scene's bar. */
static void test_rev_scene(void)
{
	static const int song[4] = {0, 0, 0, 0}, stem[4] = {0, 1, 2, 3};

	setup(0, 65536);
	scene_make(0, song, stem, NULL, NULL, 0, 255, 0, 0, NULL, NULL);
	scene_list(1);
	play_from_start();
	run(4300);
	rev_hold(ENG_T2, true, false, 80);
	const struct eng_voice *v = &E.voice[E.slot[1].va];

	CHECK(E.slot[1].rev && vrl(v));
	cue_scene();
	take_all(ENG_FWD);
	for (int b = 0; b < 1200 && E.slot[1].rev; b++) {
		step();
	}
	CHECK(!E.slot[1].rev && rev_late(v) <= 14 && v->dir == 1 && !vrl(v) && v->ipos == E.tl[0].S && E.nacks == 0);
	run(200);
	CHECK(v->ipos == E.tl[0].S && !v->under && E.underruns == 0);
}

/* A role-swap item: slot n takes the role the item names. */
static void test_role_swap(void)
{
	setup(0, 65536);
	sit[0] = (struct eng_item){.lba = LBA(0), .blocks = SLEN};
	sit[1] = (struct eng_item){.kind = ENG_IT_NONE}; /* a separator: stepped over */
	sit[2] = (struct eng_item){.lba = LBA(2), .blocks = SLEN, .swap = 0x1B}; /* 3 2 1 0 */
	eng_set_list(&E, sit, 3, 0);
	E.capacity = 2000; /* song 2 at 1.2x next to song 0 */
	faders(1023, 1023, 1023, 1023);
	run(300);
	cue_next(1);
	CHECK(E.cue_idx == 2 && E.cue >= 0);
	take_all(ENG_FWD);
	run(50);
	for (int n = 0; n < 4; n++) {
		CHECK(slot_song(n) == 2 && E.voice[E.slot[n].va].stem == 3 - n);
	}
}

/* Lane bindings: the chord level (ramped, no step at a block edge beyond the lane's own) and
 * the master ("all") effect param: the effect latches on the master, one binding's cost.
 */
static void test_lane_bind_more(void)
{
	setup_cap(0);
	int c0 = eng_fx_cycles(&E);

	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 4, -8, ENG_LB_NODE, 4, 1, 0, 0, 255, 0, 255, 255, 0, 0, 0));
	eng_lanes_set(&E, set_seal());
	CHECK(E.lane[0].on && E.fx[ENG_FX_FM].tgt == ENG_TGT_MASTER);
	CHECK(eng_fx_cycles(&E) - c0 == E.cfg.cost[ENG_CY_LANE] +
	      E.cfg.cost[ENG_CY_FILTER]); /* the lane + the master filter, no all-slots bindings */
	play_from_start();
	run(50);
	CHECK(E.nlk == 1 && E.lk[0].id == ENG_FX_FM);
	/* the chord level: a pad struck, a 1/4 square lane on its level */
	setup_chords(ENG_SRC_SONG, ENG_HOLD_CHORDS, 1);
	memset(setrec, 0, sizeof(setrec));
	set_lane(0, LANE(ENG_LS_SHAPE, 4, -8, ENG_LB_CHORD, 0, 0, 0, 0, 255, 0, 255, 255, 0, 0, 0));
	set_lane(1, LANE(ENG_LS_SHAPE, 5, 4, ENG_LB_CHORD, 0, 0, 1, 0, 255, 0, 255, 0, 0, 0, 0));
	eng_lanes_set(&E, set_seal());
	CHECK(E.lane[0].on && E.lane[1].on);
	chord_start();
	key(ENG_FN, true);
	step();
	tap(ENG_T1);
	float lo = 1.0f, hi = 0.0f;

	for (int b = 0; b < 600; b++) {
		step();
		if (E.ch.on) {
			float g = E.lchg;

			lo = g >= 0.0f && g < lo ? g : lo;
			hi = g > hi ? g : hi;
		}
	}
	key(ENG_FN, false);
	CHECK(E.ch.on && hi > lo + 0.3f && E.ltone);
	printf("  chord level lane: gain %.2f .. %.2f\n", (double)lo, (double)hi);
}

/* ---- overdub (§6.7, Phase 7d) ---- */

static uint8_t slog[1 << 16], sst[512]; /* the source jam */
static uint32_t slen;
static uint8_t olog[1 << 16], ost[512]; /* the overdub's new jam (its log, start state) */
static uint8_t olog1[1 << 16];
static uint32_t od_stop; /* the hand's Function + Play tap at this pass block (0: none) */
static uint32_t olen;

/* The hand's gestures over the pass, at its block b: fader 3 taken over (a ride), Track 4 tapped,
 * Track 1 taken (the log's cut taps on it are dropped from then on).
 */
static void od_gestures(uint32_t b)
{
	if (b >= 1000 && b < 1400 && b % 8 == 0) {
		fader(2, (int)(b - 1000) * 2);
	}
	if (b == 1500 || b == 1520) {
		key(ENG_T4, b == 1500);
	}
	if (b == 2410 || b == 2600) {
		key(ENG_T1, b == 2410);
	}
	if (od_stop && (b == od_stop || b == od_stop + 10)) {
		key(ENG_FN, b == od_stop);
	}
	if (od_stop && (b == od_stop + 2 || b == od_stop + 4)) {
		key(ENG_PLAY, b == od_stop + 2);
	}
}

/* Take the jam item: armed first = an overdub with the hand's gestures (its new log drained to
 * olog, its start state to ost); else a replay. Returns the hash of the blocks played whole in
 * PLAY (the pass's span: the end block left out, the end differs in who ends it).
 */
static uint32_t od_take(bool arm, bool mrec)
{
	uint32_t h = 2166136261u, pos = 0;

	setup(0, 65536);
	E.cfg.mrec = mrec;
	E.jam.blk = jst;
	E.jam.room = true;
	eng_set_list(&E, jitems, NSONG + 1, 0);
	olen = 0;
	mr_n = 0;
	if (arm) {
		E.cue_idx = NSONG; /* the jam cued: the arm waits for its take */
		fn_play_tap();
		run(300);
		CHECK(E.jam.mode == ENG_JAM_ARMED && E.jam.ar == (mrec ? 1 : 0));
	}
	CHECK(eng_jam_take(&E, NSONG));
	for (int b = 0; b < 20000 && (E.jam.mode != ENG_JAM_IDLE || E.jam.want); b++) {
		uint8_t was = E.jam.mode;

		if (was == ENG_JAM_FILL || was == ENG_JAM_PLAY) {
			pos += eng_jam_put(&E, jlog + pos, jlen - pos);
			E.jam.eof = pos == jlen;
		}
		if (arm && was == ENG_JAM_PLAY) {
			od_gestures(E.jam.at);
		}
		if (arm && was == ENG_JAM_FILL && !olen) {
			memcpy(ost, eng_jam_odblk(&E), 512);
		}
		step();
		if (E.jam.od) {
			olen += eng_jam_get(&E, olog + olen, (uint32_t)(sizeof(olog) - olen));
			for (uint32_t a = eng_mrec_avail(&E); a; a = eng_mrec_avail(&E)) {
				uint32_t n = eng_mrec_run(&E, 0) < a ? eng_mrec_run(&E, 0) : a;

				mr_n += n;
				eng_mrec_done(&E, n);
			}
			CHECK(E.voice[ENG_VOICES - 2].tl < 0 && E.voice[ENG_VOICES - 1].tl < 0);
			CHECK(E.jam.mode != ENG_JAM_PLAY || E.jam.ar == (mrec ? 2 : 1));
		}
		if (E.jam.mode == ENG_JAM_RECEND) {
			E.jam.done = true;
		}
		if (was == ENG_JAM_PLAY && E.jam.mode == ENG_JAM_PLAY) {
			h = hash_block(h);
		}
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.od == 0 && E.jam.ar == 0);
	return h;
}

/* Overdub: the jam taken while armed re-performs its log; the hand takes fader 3, Track 4 and
 * Track 1 over. The new jam (the source's start state + every event applied) replays the pass
 * sample for sample, every checkpoint matching, twice alike; the source stays as it was.
 */
static void test_overdub(void)
{
	uint32_t live, a, b, src, src2, n;

	(void)jam_record(true);
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.lost == 0);
	jam_items();
	slen = jlen;
	memcpy(slog, jlog, jlen);
	memcpy(sst, jst, 512);
	src = od_take(false, false); /* the source's replay */

	live = od_take(true, false); /* the overdub */
	CHECK(E.jam.lost == 0 && olen > 100 && olog[olen - 1] == ENG_JE_END);
	CHECK(E.jam.ck >= 8);
	CHECK(E.jam.taken == (1u << 12 | 1u << ENG_T4 | 1u << ENG_T1));
	CHECK(memcmp(ost, sst, JST_FLAGS) == 0 && ost[JST_FLAGS] == (sst[JST_FLAGS] | 4u));
	CHECK(memcmp(slog, jlog, slen) == 0 && memcmp(sst, jst, 512) == 0);
	CHECK(live != src);
	n = olen;
	memcpy(olog1, olog, olen);

	/* the master record on: the same new log, and its audio */
	CHECK(od_take(true, true) == live);
	CHECK(olen == n && memcmp(olog, olog1, n) == 0 && mr_n > 0);
	CHECK(memcmp(slog, jlog, slen) == 0);

	/* the new jam: its replay = the pass, every checkpoint; twice alike */
	memcpy(jlog, olog, olen);
	jlen = olen;
	memcpy(jst, ost, 512);
	jam_items();
	a = od_take(false, false);
	CHECK(E.jam.ck >= 8 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0 && E.jam.late == 0);
	b = jam_replay(900);
	CHECK(E.jam.ck_bad == 0 && E.jam.snap_bad == 0);
	CHECK(a == live);
	CHECK(jam_replay(0) == b);

	/* stopped by the hand's Function + Play tap: the new jam ends there, replays the pass */
	memcpy(jlog, slog, slen);
	jlen = slen;
	memcpy(jst, sst, 512);
	jam_items();
	od_stop = 3000;
	b = od_take(true, false);
	od_stop = 0;
	CHECK(olen < n && olog[olen - 1] == ENG_JE_END && E.jam.at < 3013); /* at the Function release */
	memcpy(jlog, olog, olen);
	jlen = olen;
	memcpy(jst, ost, 512);
	jam_items();
	CHECK(od_take(false, false) == b && E.jam.ck_bad == 0 && E.jam.snap_bad == 0);

	/* the source: unchanged, replays as before */
	memcpy(jlog, slog, slen);
	jlen = slen;
	memcpy(jst, sst, 512);
	jam_items();
	src2 = od_take(false, false);
	CHECK(src2 == src && E.jam.ck_bad == 0);
	printf("  overdub: %u B source, %u B new log, pass %08x = replay %08x, %u checkpoints\n", slen,
	       n, live, a, E.jam.ck);
}

/* ---- live input (USB audio in, eng_live) ---- */

static uint32_t live_t, live_ph;

/* One block with a USB host: two 48-frame packets of a 1 kHz sine (left) / its half (right),
 * stamped at the claim (the device counter at 64 MHz), then the block.
 */
static void lstep(bool host)
{
	int16_t pcm[96];

	for (int k = 0; host && k < 2; k++) {
		for (int i = 0; i < 48; i++, live_ph++) {
			int16_t v = (int16_t)(10000.0 * sin(2.0 * M_PI * 1000.0 * live_ph / ENG_RATE));

			pcm[2 * i] = v;
			pcm[2 * i + 1] = (int16_t)(v / 2);
		}
		live_put(&E.lv.l.in, pcm, 48, live_t);
	}
	E.lv.now = live_t;
	live_t += 128000u;
	step();
}

static double lrun(int blocks, bool host)
{
	double sq = 0.0;

	for (int b = 0; b < blocks; b++) {
		lstep(host);
		for (int i = 0; i < ENG_BLOCK; i++) {
			sq += (double)out[2 * i] * out[2 * i];
		}
	}
	return sqrt(sq / (blocks * ENG_BLOCK));
}

static void usb(int open)
{
	eng_post_io(&E, (struct eng_ev){.type = ENG_EV_USB, .v = (uint16_t)open});
}

/* rocker held + Track n tap: the cued entry into slot n. */
static void mix_tap(int n)
{
	key(ENG_FWD, true);
	lstep(true);
	key(n, true);
	lstep(true);
	key(n, false);
	lstep(true);
	key(ENG_FWD, false);
	lstep(true);
}

static void live_cue(int d)
{
	key(d > 0 ? ENG_FWD : ENG_RWD, true);
	lstep(true);
	key(d > 0 ? ENG_FWD : ENG_RWD, false);
	lstep(true);
}

/* Admission (the measured table): an open stream is armed when the mix fits (retried each
 * second); it is received (the USB's 240) only once cued, and the cue is refused over the budget.
 * The take replaces the slot's stem at no more than its cost: next to 3 other playing stems it
 * fits; over the budget all the same (a live voice costed high here, an effect latched) it sheds
 * in the guard's order (the effect fades) instead of refusing. The live slot heard through its
 * fader with the transport stopped too; host stop; release by a switch.
 */
static uint32_t live_session(bool chk)
{
	uint32_t h = 2166136261u;

	lofi_sh = 1; /* as on U1: a lo-fi song (its reads take half the CPU) */
	make_song(0, 120, 0);
	setup_cap(0);
	E.cfg.half = false; /* the live voice's arithmetic at 48 kHz (test_half has the rate) */
	live_t = 1000u;
	live_ph = 0;
	play_from_start();
	run(50);
	/* refused: the cap below what the 4 voices already take */
	int room = eng_fx_budget(&E) - eng_fx_cycles(&E);

	E.cfg.budget_pct = (uint8_t)(E.cfg.budget_pct - (room + 50) * 100 / ENG_CPU_FRAME);
	uint32_t nk = E.nacks;

	usb(1);
	lstep(true);
	if (chk) {
		CHECK(E.lv.want && !E.lv.armed && E.nacks == nk + 1 && E.lv.refused == 1);
	}
	E.cfg.budget_pct = 85; /* room made: the retry (1 s) admits it, quietly; nothing received */
	lrun(ENG_MS(1000) + 2, true);
	if (chk) {
		CHECK(E.lv.armed && E.nacks == nk + 1);
		CHECK(eng_fx_budget(&E) - eng_fx_cycles(&E) == room);
	}
	/* the cue (the live entry before song 1) over the budget: refused */
	E.cfg.budget_pct = (uint8_t)(E.cfg.budget_pct - (room - 100) * 100 / ENG_CPU_FRAME);
	live_cue(-1);
	if (chk) {
		CHECK(!E.lv.cued && E.nacks == nk + 2);
	}
	E.cfg.budget_pct = 85;
	live_cue(-1);
	if (chk) {
		CHECK(E.lv.cued && E.nacks == nk + 2);
		CHECK(eng_fx_budget(&E) - eng_fx_cycles(&E) == room - E.cfg.cost[ENG_CY_USB]);
	}
	/* an effect is latched, and the live voice is costed so that the take does not fit: it
	 * sheds the effect (a guard fade) and takes slot 2 (its own stem goes)
	 */
	int old = E.slot[1].va, room0 = room - E.cfg.cost[ENG_CY_USB]; /* cued, 4 stems */
	uint16_t lc = E.cfg.cost[ENG_CY_LIVE];

	bool lat = eng_fx_latch(&E, 0, 0); /* slot 1's filter */

	lrun(5, true);
	room = eng_fx_budget(&E) - eng_fx_cycles(&E);
	E.cfg.cost[ENG_CY_LIVE] = (uint16_t)(room + E.cfg.cost[ENG_CY_VOICE] + 1);
	nk = E.nacks;
	uint32_t fades = E.cpu_fades;

	mix_tap(ENG_T2);
	if (chk) {
		CHECK(lat && !E.fx[0].on && E.cpu_fades == fades + 1 && E.nacks == nk + 1); /* (the fade's double flash) */
		CHECK(E.lv.vn >= 0 && E.lv.slot == 1 && E.lv.drop == old && E.voice[old].tl >= 0);
	}
	E.cfg.cost[ENG_CY_LIVE] = lc;
	room = eng_fx_budget(&E) - eng_fx_cycles(&E); /* the stem still fading: both counted */
	lrun(20, true);
	if (chk) { /* next to 3 other playing stems: the stem's VOICE (and its reads) back */
		CHECK(E.lv.drop < 0 && E.slot[1].va < 0 && E.voice[old].tl < 0);
		CHECK(E.lv.l.st == LIVE_RUN && E.lv.l.uf == 1.0f && E.underruns == 0);
		CHECK(eng_fx_budget(&E) - eng_fx_cycles(&E) >= room + E.cfg.cost[ENG_CY_VOICE]);
		CHECK(E.cfg.cost[ENG_CY_LIVE] <= E.cfg.cost[ENG_CY_VOICE] && eng_fx_cycles(&E) <= eng_fx_budget(&E));
	}
	E.thawn = 0; /* no fader moved under the mix-in's keys (as no_thaw) */
	faders(0, 1023, 0, 0); /* the live slot alone */
	lrun(30, true);
	double on = lrun(250, true);

	fader(1, 0);
	lrun(300, true);
	double off = lrun(50, true);

	fader(1, 1023);
	lrun(30, true);
	if (chk) { /* 10000 x 0.5625 / sqrt 2 ~ 3977 (the interpolation a little off) */
		printf("  live: slot 2 rms %.0f, fader down %.0f, e %.1f ppm\n", on, off, E.lv.l.e * 1e6);
		CHECK(on > 3600.0 && on < 4300.0 && off < 1.0);
	}
	key(ENG_FN, true); /* Function + Play held 1 s: stop; the live slot sounds on */
	key(ENG_PLAY, true);
	lrun(ENG_MS(1100), true);
	key(ENG_PLAY, false);
	key(ENG_FN, false);
	lrun(200, true);
	double stopped = lrun(100, true);

	if (chk) {
		CHECK(!E.playing && stopped > 3600.0);
	}
	for (int b = 0; b < 300; b++) { /* hash: the live slot alone, stopped */
		lstep(true);
		for (int i = 0; i < 2 * ENG_BLOCK; i++) {
			h = (h ^ (uint16_t)out[i]) * 16777619u;
		}
	}
	/* host stop: a fade, the slot waits */
	double q = lrun(50, false);

	if (chk) {
		CHECK(q < stopped && E.lv.l.st == LIVE_WAIT && E.lv.vn >= 0 && E.lv.l.uf == 0.0f);
	}
	usb(0);
	lstep(false);
	if (chk) {
		CHECK(!E.lv.armed && !E.lv.cued && E.lv.vn >= 0);
	}
	usb(1);
	lrun(20, true);
	if (chk) {
		CHECK(E.lv.armed && E.lv.l.st == LIVE_RUN);
	}
	/* back to song 1, a mix-in tap on slot 2: the switch releases the live voice */
	key(ENG_PLAY, true); /* start again */
	lstep(true);
	key(ENG_PLAY, false);
	lstep(true);
	if (chk) { /* the host's stop took the live cue away: song 1 is cued again */
		CHECK(!E.lv.cued && E.cue >= 0);
	}
	key(ENG_T3, true); /* room for the switch's crossfade next to the live voice: cut slot 3 */
	lrun(2, true);
	key(ENG_T3, false);
	lrun(10, true);
	mix_tap(ENG_T2);
	lrun(10, true);
	if (chk) {
		CHECK(E.lv.vn < 0 && E.lv.slot < 0 && E.slot[1].vb >= 0);
	}
	lrun(ENG_MS(2000), true); /* the switch's crossfade (a beat) */
	if (chk) {
		CHECK(E.lv.vn < 0 && E.lv.slot < 0 && E.slot[1].va >= 0);
		CHECK(eng_fx_budget(&E) - eng_fx_cycles(&E) ==
		      room0 + E.cfg.cost[ENG_CY_USB] + E.cfg.cost[ENG_CY_VOICE] - E.cfg.cost[ENG_CY_CUT]);
	}
	lofi_sh = 0;
	make_song(0, 120, 0);
	return h;
}

static void test_live(void)
{
	uint32_t a = live_session(true), b = live_session(false);

	CHECK(a == b);
	printf("  determinism (live): %08x\n", a);
}

/* ---- USB-MIDI clock and transport ---- */

/* A DAW's clock: 24 a beat from us0; each clock reaches the device at the next 1 ms USB frame
 * + 0-150 us of the USB thread (jit), stamped in us (live_hz 1 MHz). Block b's claim is b x
 * 2,000 us, so a stamp's output frame is stamp x 0.048 (T = b x 96). A Start goes just before
 * clock start_at; ideal times measure the errors.
 */
static struct {
	double us0, per, arr, start_stamp;
	uint32_t i, x;
	int start_at;
	bool on, jit;
} daw;

/* The USB delivery's mean delay (us): half a 1 ms frame + half the thread's 0-150 us. The device
 * sees only arrivals: a constant latency (nudged like any output latency) is not a phase error.
 */
#define DAW_LAT 575.0

static double daw_t(uint32_t i)
{
	return daw.us0 + daw.per * i;
}

static void daw_set(double bpm, double us0, bool jit, int start_at)
{
	daw.per = 60e6 / bpm / 24.0;
	daw.us0 = us0;
	daw.i = 0;
	daw.on = true;
	daw.jit = jit;
	daw.x = 0x9E3779B9u;
	daw.arr = -1.0;
	daw.start_at = start_at;
}

/* The DAW changes tempo from its next clock on. */
static void daw_tempo(double bpm)
{
	double t = daw_t(daw.i);

	daw.per = 60e6 / bpm / 24.0;
	daw.us0 = t - daw.per * daw.i;
}

static void mdstep(void)
{
	uint32_t now = E.blk * 2000u;

	E.lv.now = now;
	while (daw.on) {
		if (daw.arr < 0.0) {
			double t = daw_t(daw.i);

			daw.x ^= daw.x << 13;
			daw.x ^= daw.x >> 17;
			daw.x ^= daw.x << 5;
			daw.arr = daw.jit ? ceil(t / 1000.0) * 1000.0 + (double)(daw.x % 151u) : t;
		}
		if (daw.arr > now) {
			break;
		}
		if ((int)daw.i == daw.start_at) {
			eng_midi_put(&E, 0xFA, 0, (uint32_t)daw.arr);
			daw.start_stamp = daw.arr;
		}
		eng_midi_put(&E, 0xF8, 0, (uint32_t)daw.arr);
		daw.i++;
		daw.arr = -1.0;
	}
	jstep();
}

/* Our grid against the DAW's beat at its clock i (bar 1 = clock b1), frames: our nearest beat
 * point - the DAW's beat; *bar = our beat in the bar there.
 */
static double daw_phase(uint32_t i, uint32_t b1, int *bar)
{
	double b = (double)E.beat_q / 4294967296.0, g = (double)E.g0_q / 4294967296.0;
	double m = (daw_t(i) + DAW_LAT) * 0.048 - (double)(E.T - (uint64_t)E.M), x = fmod(m - g, b);
	double want = (double)((i - b1) % 24) / 24.0 * b;

	x = x < 0.0 ? x + b : x;
	x -= want;
	x = x > b / 2 ? x - b : x < -b / 2 ? x + b : x;
	*bar = (int)(((int64_t)floor((m - g + b / 2) / b) + E.g0_k) % E.bpb);
	return -x;
}

/* bpm at `bpm`, clock first (pre beats before the Start, 0 = it starts with the Start): the
 * worst BPM and phase error (frames, against the DAW's beat + DAW_LAT) from beat 1 to beat 16
 * after bar 1, the beats whose bar position is not the DAW's, and the first beat from which
 * every beat is within +/-0.1 BPM, +/-1 ms and on its bar position (17: none).
 */
static void midi_run(double bpm, int pre, double *ebpm, double *eph, int *ebar, int *conv)
{
	bool ok[17] = {false};

	setup(0, 65536);
	E.cfg.live_hz = 1e6f;
	faders(1023, 1023, 1023, 1023);
	run(300);
	daw_set(bpm, E.blk * 2000.0 + 700.0, true, 24 * pre);
	*ebpm = *eph = 0.0;
	*ebar = 0;
	uint32_t b1 = (uint32_t)(24 * pre), next = b1;
	bool was = false;

	while (daw.i < b1 + 24 * 16 + 2) {
		mdstep();
		if (E.playing && !was) { /* the Start's block: bar 1 at its clock, the songs at bar 1 */
			double t0 = (double)(E.T - ENG_BLOCK - (uint64_t)(E.M - ENG_BLOCK));

			CHECK(fabs(t0 - daw.start_stamp * 0.048) < 1.0);
			CHECK(E.g0_q == 0 && E.g0_k == 0 && E.started);
			const struct eng_song *g = &E.tl[0].song; /* bar 1 = its cue point */
			int64_t cue = (int64_t)g->downbeat +
				      (int64_t)(g->cue * g->beats_per_bar * ((uint64_t)2880000u * 65536u / g->bpm));

			CHECK(llabs(E.tl[0].S - cue - (int64_t)((uint64_t)E.M * E.tl[0].inc_q >> 32)) <= 2);
		}
		was = E.playing;
		while (E.playing && daw_t(next) * 0.048 < (double)E.T) { /* a DAW beat in this block */
			int j = (int)(next - b1) / 24, bar;
			double ph = fabs(daw_phase(next, b1, &bar)), eb = fabs((double)E.bpm / 65536.0 - bpm);

			if (j >= 1 && j <= 16) {
				*ebpm = eb > *ebpm ? eb : *ebpm;
				*eph = ph > *eph ? ph : *eph;
				*ebar += bar != j % 4;
				ok[j] = eb <= 0.1 && ph <= 48.0 && bar == j % 4;
			}
			next += 24;
		}
	}
	for (*conv = 17; *conv > 1 && ok[*conv - 1]; --*conv) {
	}
}

static uint32_t midi_codes(int code)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < jlen;) {
		while (jlog[i] & 0x80) {
			i++;
		}
		uint8_t c = jlog[i + 1];

		i += 2;
		if (c < ENG_JE_FDELTA) {
			while (jlog[i] & 0x80) {
				i++;
			}
			i++;
		} else {
			i += c == ENG_JE_TEMPO ? 4 : c == ENG_JE_XPORT ? 5 : c == ENG_JE_CPU || c == ENG_JE_NACK || c == ENG_JE_END ? 0 : c < ENG_JE_FABS || c == ENG_JE_UNDER ? 1 : 2;
		}
		n += c == code;
	}
	return n;
}

/* Spec 9b: a DAW clock at 60-200 BPM (USB frames + thread jitter) holds the master within
 * +/-0.1 BPM and the beat within +/-1 ms after 1 beat; Start lands bar 1 on the next clock.
 */
static void test_midi_clock(void)
{
	static const double bpms[] = {60.0, 87.5, 120.0, 133.33, 174.0, 200.0};
	double eb, ep;
	int bar, conv;

	for (int i = 0; i < 6; i++) {
		midi_run(bpms[i], 2, &eb, &ep, &bar, &conv); /* the clock runs before the Start */
		CHECK(eb <= 0.1 && ep <= 48.0 && bar == 0 && conv == 1 && E.underruns == 0);
		printf("  midi clock %6.2f BPM, clock first: from beat 1 bpm +/-%.3f, phase +/-%.3f ms\n",
		       bpms[i], eb, ep / 48.0);
		midi_run(bpms[i], 0, &eb, &ep, &bar, &conv); /* the clock starts with the Start */
		CHECK(conv <= 4 && E.underruns == 0);
		printf("  midi clock %6.2f BPM, clock from the Start: within both from beat %d\n", bpms[i],
		       conv);
	}
	/* the clock goes: the master glides back to the lead's 120 over 2 bars; taps take again */
	midi_run(140.0, 2, &eb, &ep, &bar, &conv);
	CHECK(E.ck.on && E.tap_bpm == E.bpm && E.cfg.cost[ENG_CY_MIDI] > 0);
	int room = eng_fx_budget(&E);

	daw.on = false;
	for (int b = 0; b < 200; b++) {
		mdstep();
	}
	CHECK(!E.ck.on && E.tap_bpm == 0 && E.bpm_steps > 0);
	CHECK(eng_fx_budget(&E) == room + E.cfg.cost[ENG_CY_MIDI]);
	run(3000);
	CHECK(E.bpm == 120u << 16);
}

/* Stop pauses at once; a Song Position while stopped locates; Continue plays from it on the next
 * clock, bar and beat on the DAW's; taps nack while a clock holds.
 */
static void test_midi_transport(void)
{
	double eb, ep;
	int bar, conv;

	midi_run(120.0, 2, &eb, &ep, &bar, &conv);
	eng_midi_put(&E, 0xFC, 0, E.blk * 2000u);
	mdstep();
	CHECK(!E.playing);
	uint32_t nacks = E.nacks;
	static const int8_t seq[][3] = { /* the draw context (Function tap, then held), vol+ taps */
		{ENG_FN, 1, 1}, {ENG_FN, 0, 10}, {ENG_FN, 1, 20}, {ENG_VUP, 1, 1}, {ENG_VUP, 0, 100},
		{ENG_VUP, 1, 1}, {ENG_VUP, 0, 100}, {ENG_VUP, 1, 1}, {ENG_VUP, 0, 10}, {ENG_FN, 0, 20}};

	for (int i = 0; i < 10; i++) { /* the clock keeps coming (the DAW stopped, its clock not) */
		key(seq[i][0], seq[i][1]);
		for (int b = 0; b < seq[i][2]; b++) {
			mdstep();
		}
	}
	CHECK(E.nacks >= nacks + 3 && E.ck.on && E.tap_bpm == E.bpm);
	eng_midi_put(&E, 0xF2, 32, E.blk * 2000u); /* bar 3 */
	mdstep();
	mdstep();
	CHECK(llabs(E.M - (int64_t)(((uint64_t)32 * (E.beat_q >> 2)) >> 32)) <= 2);
	for (int b = 0; b < 30; b++) {
		mdstep();
	}
	uint32_t c = daw.i;

	eng_midi_put(&E, 0xFB, 0, E.blk * 2000u - 100u);
	while (!E.playing && daw.i < c + 30) {
		mdstep();
	}
	CHECK(E.playing);
	/* the clock that started it is bar 3, beat 1: phase and bar from there */
	uint32_t b1 = daw.i - 1 - 32 * 6, next = daw.i - 1 + 24, end = next + 24 * 8;
	double worst = 0.0;
	int bad = 0;

	while (daw.i < end) {
		mdstep();
		while (daw_t(next) * 0.048 < (double)E.T) {
			double ph = daw_phase(next, b1, &bar);

			worst = fabs(ph) > worst ? fabs(ph) : worst;
			bad += bar != (int)((next - b1) / 24) % 4;
			next += 24;
		}
	}
	CHECK(worst <= 48.0 && bad == 0 && E.underruns == 0);
	printf("  midi transport: stop, song position bar 3, continue: phase +/-%.3f ms, bars %s\n",
	       worst / 48.0, bad ? "off" : "on the DAW's");
}

/* ---- the replay's loop (cfg.jam_loop) ---- */

static void (*jl_gest)(uint32_t b); /* the take's gestures at its block b (NULL: none) */
static uint32_t jl_pos;             /* the app's place in the log */
static int jl_pass;                 /* loop points passed */
static uint32_t jl_len;             /* the pass the last loop point ended, blocks */
static int64_t jl_ph;               /* ... and the frames its block began after a bar line */
static int jl_big;                  /* the last block's largest sample step */
static int16_t jl_last[2];
static bool jl_rev0;               /* jl_record: slot 3 reversed before the take */

/* The take: armed while playing, begun on the bar, `len` blocks of jl_gest, ended by Function +
 * Play tapped (the log holds Function at its end) or by the app (what the log holds stays held).
 */
static void jl_record(int len, bool app)
{
	setup(0, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = 0;
	if (jam_bk) {
		E.cfg.pads = ENG_PAD_GRAIN;
	}
	play_from_start();
	run(700);
	if (jl_rev0) { /* slot 3 reversed before the take: its start state has it so */
		run(1500);
		rev_hold(ENG_T3, true, false, 40);
		CHECK(E.slot[2].rev);
	}
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_REC && E.jam.at == 1);
	for (uint32_t b = 1; b < (uint32_t)len; b++) {
		if (jl_gest) {
			jl_gest(b);
		}
		jstep();
	}
	if (app) {
		eng_jam_arm(&E);
	} else {
		fn_play_tap();
	}
	for (int i = 0; i < 2000 && E.jam.mode != ENG_JAM_IDLE; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.lost == 0 && jlen && jlog[jlen - 1] == ENG_JE_END);
	jam_items();
}

/* step() with the app's side of a replay: the log fed, and fed again from its first event when
 * the engine asks (jam.again).
 */
static void jl_step(void)
{
	uint32_t at = E.jam.at;
	int64_t st = (int64_t)(E.beat_q * E.bpb), x = (int64_t)((uint64_t)E.M << 32) - (E.g0_q - (int64_t)E.g0_k * (int64_t)E.beat_q);

	if (E.jam.mode == ENG_JAM_FILL || E.jam.mode == ENG_JAM_PLAY) {
		if (E.jam.again) {
			jl_pos = 0;
			E.jam.eof = false;
			E.jam.again = false;
		}
		jl_pos += eng_jam_put(&E, jlog + jl_pos, jlen - jl_pos);
		E.jam.eof = jl_pos == jlen;
	}
	step();
	if (E.jam.mode == ENG_JAM_PLAY && E.jam.at < at) {
		jl_pass++;
		jl_len = at;
		jl_ph = st ? (x - x / st * st) >> 32 : 0;
	}
	jl_big = 0;
	for (int i = 0; i < ENG_BLOCK * 2; i++) {
		int d = out[i] - (i < 2 ? jl_last[i] : out[i - 2]);

		jl_big = (d < 0 ? -d : d) > jl_big ? (d < 0 ? -d : d) : jl_big;
	}
	jl_last[0] = out[ENG_BLOCK * 2 - 2];
	jl_last[1] = out[ENG_BLOCK * 2 - 1];
}

static void jl_take(int lat, bool loop)
{
	setup(lat, 65536);
	E.cfg.jam_loop = loop;
	E.jam.blk = jst;
	E.jam.room = true;
	eng_set_list(&E, jitems, NSONG + 1, 0);
	jl_pos = 0;
	jl_pass = 0;
	CHECK(eng_jam_take(&E, NSONG));
	for (int i = 0; i < 5000 && E.jam.mode != ENG_JAM_PLAY; i++) {
		jl_step();
	}
	CHECK(E.jam.mode == ENG_JAM_PLAY);
}

/* On to the jam's block `at` of pass `pass` (the next one rendered). */
static void jl_to(int pass, uint32_t at)
{
	for (int i = 0; i < 40000 && E.jam.mode == ENG_JAM_PLAY && (jl_pass < pass || E.jam.at < at); i++) {
		jl_step();
	}
	CHECK(E.jam.mode == ENG_JAM_PLAY && jl_pass == pass && E.jam.at == at);
}

/* What a pass must come back to: the clock, the songs' places, the slots, the keys. */
static uint32_t jl_sig(void)
{
	uint32_t h = 2166136261u;
	int64_t v[3] = {E.M, E.g0_q, E.tl[0].S};

	h = eng_crc32((const uint8_t *)v, sizeof(v)) ^ E.tl[0].sfrac ^ E.keys << 8 ^ E.g0_k;
	for (int n = 0; n < ENG_SLOTS; n++) {
		h = h * 16777619u ^ (uint32_t)(E.slot[n].cut | E.slot[n].rev << 1 | E.slot[n].half << 2) ^ E.fpos[n] << 4 ^
		    (uint32_t)(E.slot[n].vol.tgt * 65536.0f) << 14;
		h = h * 16777619u ^ (uint32_t)(E.slot[n].mac.tgt * 65536.0f);
	}
	return h;
}

static void jl_g1(uint32_t b)
{
	if (b == 100 || b == 110) {
		fader(0, b == 100 ? 300 : 800);
	}
	if (b == 200 || b == 210 || b == 600 || b == 610) {
		key(ENG_T2, b % 100 == 0); /* slot 2 cut, back at 600 */
	}
	if (b == 400) {
		fader(2, 500);
	}
	if (b == 800 || b == 810) {
		key(ENG_T4, b == 800); /* slot 4 cut, to the end */
	}
	if (b == 900 || b == 1100) {
		key(ENG_T3, b == 900); /* slot 3 cut while held */
	}
	if (b == 1200 || b == 1400) {
		key(ENG_FN, b == 1200); /* Function: slot 2's flavor macro */
	}
	if (b == 1250 || b == 1260) {
		fader(1, b == 1250 ? 200 : 700);
	}
}

/* A replayed jam loops: 1.5 bars taken, 2 played each pass; every pass begins as the first did
 * (clock, places, slots, to the frame) and sounds as the one before it; the seam's largest sample
 * step is no more than the same music's with no seam; no underrun over 5 loops at a read served
 * every 1, 4 and 8 blocks; the log's Function, held at its end, is let go at the loop point and
 * never arms the power-off; the checkpoints are the first pass's.
 */
static void test_jam_loop(void)
{
	static uint32_t sig[2048], aud[2048];

	for (int g = 0; g < 2; g++) {
		jl_gest = g ? jl_g1 : NULL;
		jl_record(1500, false);
		for (int lat = 0; lat < 8; lat = lat ? 2 * lat + 1 : 3) {
			int bad = 0, differ = 0, same = 0, over = 0, fn = 0, armed = 0, since = 100;
			uint32_t nacks;

			jl_take(lat, true);
			nacks = E.nacks;
			for (int i = 0; i < 12000 && jl_pass < 5 && E.jam.mode == ENG_JAM_PLAY; i++) {
				uint32_t at = E.jam.at;
				int pass = jl_pass;

				fn += E.jam.lp & 1u && (E.keys >> ENG_FN & 1u);
				jl_step();
				armed += E.off_armed;
				since = jl_pass != pass ? 0 : since + 1;
				if (jl_pass != pass) {
					CHECK(jl_len == 2000 && jl_ph < ENG_BLOCK && !(E.keys >> ENG_FN & 1u) && E.jam.lp == 2);
					at = 0;
				}
				if (at >= 2048) {
					continue;
				}
				uint32_t x = jl_sig(), a = hash_block(2166136261u);

				if (jl_pass == 0) {
					sig[at] = x;
					/* (the same music with no seam: the song over the bar line inside the take, and the blocks
					 * the seam joins)
					 */
					same = (at < 16 || (at >= 984 && at < 1016) || at >= 1984) && jl_big > same ? jl_big : same;
				} else {
					bad += at > 0 && sig[at] != x;
					differ += jl_pass > 1 && aud[at] != a;
					over = since < 16 && jl_big > over ? jl_big : over;
				}
				aud[at] = a;
			}
			CHECK(jl_pass == 5 && E.jam.mode == ENG_JAM_PLAY && E.playing && bad == 0 && differ == 0);
			CHECK((g || over <= same + same / 4) && E.underruns == 0 && P.bad == 0 && E.nacks == nacks);
			CHECK(E.jam.ck == 2 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0 && E.jam.late == 0);
			CHECK(fn == 0 && !armed && P.offs == 0); /* (the tap that ended the take: let go at its end) */
			printf("  jam loop%s, a read every %d: 5 loops of 2 bars, each as the first, the seam's largest sample step %d (%d with no seam), 0 underruns\n",
			       g ? " with gestures" : "", lat + 1, over, same);
		}
	}
	/* ended 20 ms before the bar on a slow card: the start places are read from where the whole log
	 * is in hand, before its end is played, so the loop is on that bar, no underrun
	 */
	jl_gest = NULL;
	jl_record(1986, false);
	jl_take(7, true);
	for (int i = 0; i < 12000 && jl_pass < 3 && E.jam.mode == ENG_JAM_PLAY; i++) {
		jl_step();
	}
	CHECK(jl_pass == 3 && jl_len == 2000 && E.underruns == 0);
	printf("  jam loop ended 20 ms before the bar, a read every 8: %u bars a pass, 0 underruns\n", jl_len / 1000);
	/* ended 20 ms after the bar line (the late window): the loop ends on that line, 2 bars a pass.
	 * The place past the line is read first (40 ms), and each pass begins as far into the take as
	 * its loop point is past the line. A card too slow for that (a read every 8): the next line.
	 * 80 ms after the line: 3 bars
	 */
	for (int lat = 0; lat < 8; lat = lat ? 2 * lat + 1 : 3) {
		int n = 0, per[3] = {0, 0, 0};
		uint32_t a1 = 0;

		jl_record(2006, false);
		jl_take(lat, true);
		for (int i = 0; i < 12000 && jl_pass < 3 && E.jam.mode == ENG_JAM_PLAY; i++, n++) {
			int pass = jl_pass;

			jl_step();
			if (jl_pass != pass) {
				per[pass] = n;
				n = 0;
				if (lat < 7) {
					CHECK(jl_len + 1 - E.jam.at == 2000 && E.jam.at > 20 && E.jam.at <= 41 &&
					      jl_ph / ENG_BLOCK == E.jam.at - 1);
				} else {
					CHECK(jl_len == 3000 && E.jam.at == 1 && jl_ph < ENG_BLOCK);
				}
			}
			if (E.jam.at == 500) {
				CHECK(jl_pass < 2 || a1 == hash_block(2166136261u));
				a1 = hash_block(2166136261u);
			}
		}
		CHECK(jl_pass == 3 && per[1] == (lat < 7 ? 2000 : 3000) && per[2] == per[1] && E.underruns == 0 && E.nacks == 0);
	}
	jl_record(2036, false);
	jl_take(0, true);
	jl_to(1, 100);
	CHECK(jl_len == 3000 && jl_ph < ENG_BLOCK && E.underruns == 0);
	printf("  jam loop ended 20 ms after the bar line: the loop ends on the line, 2 bars a pass; 80 ms after: 3 bars\n");
}

static void jl_hand_tap(int k)
{
	key(k, true);
	jl_step();
	jl_step();
	key(k, false);
	jl_step();
}

static void jl_g_rev(uint32_t b)
{
	if (b == 1210 || b == 1280) {
		key(ENG_T3, b == 1210); /* Track 3 held + fwd: slot 3 reversed, to the take's end */
	}
	if (b == 1215 || b == 1220) {
		key(ENG_FWD, b == 1215);
	}
}

/* A reversed slot over a looping replay's loop point, at a read every block, every 4, every 8, no
 * underrun in 4 passes. A slot the log reversed: forward again from the start place, reversed by
 * the log again in the next pass, into the same loop. A slot the start state has reversed: a new
 * loop from its start place, the same each pass. A slot the hand reversed: it keeps its loop.
 */
static void test_jam_loop_rev(void)
{
	for (int k = 0; k < 9; k++) {
		int lat = k % 3 ? 4 * (k % 3) - 1 : 0, mode = k / 3;
		const struct eng_voice *v;
		int64_t ra[4] = {0};
		uint64_t rl = 0;
		bool ok = true;

		if (k % 3 == 0) {
			jl_gest = mode == 0 ? jl_g_rev : NULL;
			jl_rev0 = mode == 1;
			jl_record(1500, false);
			jl_rev0 = false;
		}
		jl_take(lat, true);
		v = &E.voice[E.slot[2].va];
		if (mode == 1) { /* the recall: its loop from the start place, the bars before it */
			CHECK(E.slot[2].rev && v->dir < 0 && vrl(v) >= (uint64_t)(2 * 96000) << 32);
			int64_t d = v->ra + (int64_t)(vrl(v) >> 32) - (E.tl[0].S - (int64_t)E.jam.at * ENG_BLOCK);

			CHECK(d >= -2 * ENG_BLOCK && d <= 2 * ENG_BLOCK);
			rl = vrl(v);
		}
		if (mode == 2) { /* the hand: Track 3 held + fwd in the first pass */
			jl_to(0, 600);
			key(ENG_T3, true);
			jl_step();
			jl_hand_tap(ENG_FWD);
			for (int i = 0; i < 40; i++) {
				jl_step();
			}
			key(ENG_T3, false);
			jl_step();
			CHECK(E.slot[2].rev && vrl(v) && E.jam.taken >> ENG_T3 & 1u);
			rl = vrl(v);
		}
		for (int pass = 0; pass < 4; pass++) {
			jl_to(pass, 1100);
			ra[pass] = v->ra;
			ok &= mode == 0 ? !E.slot[2].rev && v->dir == 1 && !vrl(v) && v->ipos == E.tl[0].S
					: (mode == 1 || pass) ? E.slot[2].rev && v->dir < 0 && vrl(v) == rl && v->ipos > v->ra : true;
			jl_to(pass, 1400);
			ok &= mode == 2 || !mode == (vrl(v) == (uint64_t)(2 * 96000) << 32);
			ok &= mode == 1 || (E.slot[2].rev && v->dir < 0 && vrl(v));
			ok &= !pass || mode == 0 || ra[pass] == ra[pass - 1]; /* (the start state's loop each pass; the hand's own, kept) */
		}
		jl_to(4, 50);
		CHECK(ok && jl_len == 2000 && E.underruns == 0 && E.nacks == 0 && E.playing);
		CHECK(mode == 0 ? !E.slot[2].rev && v->dir == 1 && !vrl(v) : E.slot[2].rev && v->dir < 0 && vrl(v) == rl);
	}
	jl_gest = NULL;
	printf("  jam loop, a reversed slot: the log's forward again at the loop point, the start state's in a new loop from its start place, the hand's kept; a read every 1, 4, 8, no underrun\n");
}

/* The hand in a looping replay: a control is the hand's from its first press or move; the log's
 * events for it are dropped and the loop point leaves it alone, and puts the others back.
 */
static void test_jam_loop_hand(void)
{
	jl_gest = jl_g1;
	jl_record(1500, false);
	/* a fader: slot 1's volume is the hand's; slot 3's is the log's, back at the loop point */
	jl_take(0, true);
	jl_to(0, 300);
	CHECK(fabsf(E.slot[0].vol.tgt - 800.0f / 1023.0f) < 0.01f && E.jam.taken == 0);
	fader(0, 600);
	jl_to(0, 1900);
	CHECK(E.jam.taken == 1u << 10 && fabsf(E.slot[0].vol.tgt - 600.0f / 1023.0f) < 0.01f);
	CHECK(fabsf(E.slot[2].vol.tgt - 500.0f / 1023.0f) < 0.01f);
	jl_to(1, 150);
	CHECK(fabsf(E.slot[0].vol.tgt - 600.0f / 1023.0f) < 0.01f && E.fpos[0] == 600 && E.slot[2].vol.tgt == 1.0f);
	jl_to(1, 450);
	CHECK(fabsf(E.slot[2].vol.tgt - 500.0f / 1023.0f) < 0.01f && E.fpos[0] == 600);
	/* a Track key: slot 2's cut is the hand's; slot 4's is the log's */
	jl_take(0, true);
	jl_to(0, 300);
	CHECK(E.slot[1].cut);
	jl_hand_tap(ENG_T2);
	CHECK(!E.slot[1].cut && E.jam.taken == 1u << ENG_T2);
	jl_to(0, 700);
	CHECK(!E.slot[1].cut); /* (the log's tap at 600: dropped) */
	jl_hand_tap(ENG_T2);
	jl_to(0, 1900);
	CHECK(E.slot[1].cut && E.slot[3].cut);
	jl_to(1, 50);
	CHECK(E.slot[1].cut && !E.slot[3].cut);
	jl_to(1, 250);
	CHECK(E.slot[1].cut);
	jl_to(1, 850);
	CHECK(E.slot[1].cut && E.slot[3].cut);
	/* a key the log holds when the hand presses it: the hand holds it from there */
	jl_take(0, true);
	jl_to(0, 1000);
	CHECK((E.keys >> ENG_T3 & 1u) && E.slot[2].cut);
	key(ENG_T3, true);
	jl_to(0, 1150);
	CHECK((E.keys >> ENG_T3 & 1u) && E.slot[2].cut && E.jam.taken == 1u << ENG_T3); /* (the log let go at 1100) */
	key(ENG_T3, false);
	jl_to(0, 1160);
	CHECK(!(E.keys >> ENG_T3 & 1u) && !E.slot[2].cut);
	/* Function: the layer is the hand's, held over the loop point; the log's moves land in it */
	jl_take(0, true);
	jl_to(0, 1300);
	CHECK((E.keys >> ENG_FN & 1u) && E.ctx == 1);
	key(ENG_FN, true);
	jl_to(0, 1450);
	CHECK((E.keys >> ENG_FN & 1u) && E.ctx == 1 && E.jam.taken == 1u << ENG_FN);
	jl_to(1, 150);
	CHECK(jl_len == 2000 && (E.keys >> ENG_FN & 1u) && E.ctx == 1 && !E.off_armed && E.slot[0].vol.tgt == 1.0f);
	key(ENG_FN, false);
	jl_to(1, 160);
	CHECK(!(E.keys >> ENG_FN & 1u) && E.ctx == 0);
	jl_to(1, 1300);
	CHECK(!(E.keys >> ENG_FN & 1u) && E.ctx == 0 && E.underruns == 0);
	/* a key the hand holds over the loop point keeps its time: 200 ms over it is a tap (the cut
	 * stays), 600 ms a hold (the cut ends with it). The take was ended by the Function + Play tap:
	 * its Function is let go at the take's end, so from there to the bar line the Track key is the
	 * home layer's, a cut
	 */
	jl_gest = NULL;
	jl_record(1500, false);
	jl_take(0, true);
	jl_to(0, 1520);
	CHECK(E.keys == 0 && E.ctx == 0 && E.jam.lp == 1 && !E.snb.st && !E.snb.at);
	jl_to(0, 1940);
	key(ENG_T1, true);
	jl_to(1, 40);
	CHECK(jl_len == 2000);
	key(ENG_T1, false);
	jl_to(1, 45);
	CHECK(E.slot[0].cut);
	jl_to(1, 1800);
	key(ENG_T1, true);
	jl_to(2, 100);
	CHECK(!E.slot[0].cut);
	key(ENG_T1, false);
	jl_to(2, 105);
	CHECK(E.slot[0].cut && E.underruns == 0);
	printf("  jam loop, the hand: a fader, a Track key, a key the log holds, Function, each the hand's over the loop point; a held key's tap and hold over it\n");
}

static void jl_g_spd(uint32_t b)
{
	if (b == 300 || b == 313) {
		key(ENG_FN, b == 300); /* Function + rwd tapped: the song a step slower, to the end */
	}
	if (b == 301 || b == 307) {
		key(ENG_RWD, b == 301);
	}
}

/* A pass that ends at another song speed than it began: the step goes back at the end event by
 * its own rule (on a beat, its tracks read ahead) and the loop comes on the first bar line after
 * it, on the song's own tracks again; a song with baked speeds the same. A rocker the hand has:
 * the speed is the hand's, the log's taps are dropped and the loop is on the hand's bars.
 */
static void test_jam_loop_speed(void)
{
	for (int baked = 0; baked < 2; baked++) {
		uint32_t len[2];

		jam_bk = true; /* a granular set: the rocker under Function is the song speed */
		if (baked) {
			lofi_half = true;
			spd_bake_song(0x04, 3);
		}
		jl_gest = jl_g_spd;
		jl_record(1500, false);
		CHECK(E.spd_i == -1 && E.tl[0].bstep == -baked);
		jl_take(0, true);
		for (int pass = 0; pass < 2; pass++) {
			jl_to(pass, 1400);
			CHECK(E.spd_i == -1 && E.bpm == 90u << 16 && E.tl[0].bstep == -baked);
			jl_to(pass + 1, 50);
			CHECK(E.spd_i == 0 && !E.bpm_steps && E.bpm == 120u << 16 && E.tl[0].bstep == 0 && jl_ph < ENG_BLOCK);
			len[pass] = jl_len;
		}
		CHECK(len[0] == len[1] && E.underruns == 0 && E.spd_forced == 0 && E.jam.ck_bad == 0 && E.jam.snap_bad == 0);
		printf("  jam loop over a speed turn%s: the step back at the end, the loop on the bar after it (%u blocks a pass), on the song's own tracks, 0 underruns\n",
		       baked ? ", baked speeds" : "", len[0]);
		/* the hand's rocker (under its own Function): a step further down, kept */
		jl_take(0, true);
		jl_to(0, 600);
		key(ENG_FN, true);
		jl_step();
		key(ENG_RWD, true);
		jl_to(0, 608);
		key(ENG_RWD, false);
		jl_to(0, 614);
		key(ENG_FN, false);
		jl_to(0, 1400);
		CHECK(E.spd_i == -2 && !E.bpm_steps && (E.jam.taken & (1u << ENG_RWD | 1u << ENG_FWD)) == (1u << ENG_RWD | 1u << ENG_FWD));
		uint32_t bpm = E.bpm;

		jl_to(1, 50);
		CHECK(E.spd_i == -2 && E.bpm == bpm && bpm < 90u << 16 && jl_ph < ENG_BLOCK);
		jl_to(1, 1400);
		CHECK(E.spd_i == -2 && E.bpm == bpm); /* (the log's tap at 300: dropped) */
		jl_to(2, 50);
		/* (the hand's bars: a take that ends in the late window after one loops there) */
		CHECK(E.spd_i == -2 && jl_ph < 30 * 48 + 26 * ENG_BLOCK && E.underruns == 0);
	}
	printf("  jam loop, the hand's rocker: the speed is the hand's over the loop point, the loop on its bars\n");
	jam_bk = false;
	lofi_half = false;
	make_songs();
}

static void jl_g_wash(uint32_t b)
{
	if (b == 300) {
		key(ENG_FN, true); /* Function held to the end: fader 2 to the top, the wash up */
	}
	if (b == 302 || b == 320) {
		fader(1, b == 320 ? 1020 : 0); /* (taken at its bottom, then up) */
	}
}

/* The wash a pass leaves up is down again after the loop point (the start state holds none), by
 * its own move; the wash's fader moved by the hand under the log's Function: the level is the
 * hand's; Function taken by the hand: the layer and the wash are.
 */
static void test_jam_loop_wash(void)
{
	lofi_half = true;
	jam_bk = true;
	bake_songs(3);
	jl_gest = jl_g_wash;
	jl_record(1500, true);
	for (int who = 0; who < 3; who++) {
		jl_take(0, true);
		jl_to(0, 800);
		CHECK(E.bk.cur > 0 && (E.keys >> ENG_FN & 1u));
		if (who == 1) {
			fader(1, 1000);
		} else if (who == 2) {
			key(ENG_FN, true);
		}
		jl_to(0, 1900);
		CHECK(E.bk.cur > 0 && E.jam.taken == (who == 1 ? 1u << 11 : who == 2 ? 1u << ENG_FN : 0u));
		jl_to(1, 290);
		CHECK(jl_len == 2000 && (who ? E.bk.cur > 0 && E.bk.want > 0 : E.bk.cur == 0 && E.bk.want == 0 && !E.bk.st));
		CHECK(!(E.keys >> ENG_FN & 1u) == (who != 2) && E.gr.layer == 0);
		jl_to(1, 1900);
		CHECK(E.bk.cur > 0 && E.underruns == 0 && E.playing);
		jl_to(2, 100);
		CHECK(E.underruns == 0 && E.nacks == 0);
	}
	printf("  jam loop, the wash: down again after the loop point; the hand's fader 2 under the log's Function, or its Function: left up\n");
	jam_bk = false;
	lofi_half = false;
	make_songs();
}

struct jl_end {
	uint8_t mode, playing, ctx, od, ar, lp, wait;
	uint32_t keys;
};

static struct jl_end jl_stop(void)
{
	key(ENG_FN, true);
	jl_step();
	key(ENG_PLAY, true);
	jl_step();
	jl_step();
	CHECK(!(E.keys >> ENG_PLAY & 1u) && E.playing);
	key(ENG_PLAY, false);
	jl_step();
	key(ENG_FN, false);
	for (int i = 0; i < 50; i++) {
		jl_step();
	}
	return (struct jl_end){.mode = E.jam.mode, .playing = E.playing, .ctx = E.ctx, .od = E.jam.od, .ar = E.jam.ar,
			       .lp = E.jam.lp, .keys = E.keys,
			       .wait = (uint8_t)(E.slot[0].wait | E.slot[1].wait << 1 | E.slot[2].wait << 2 | E.slot[3].wait << 3)};
}

/* Function + Play: held by the hand it is nothing (the engine's own Function + Play hold, the
 * transport stop, never sees the Play); tapped in the second pass it stops, and leaves the unit
 * as a replay stopped with no loop leaves it. The power-off hold: never the log's Function (the
 * unit stopped under it, 3.8 s: not armed), the hand's own counts.
 */
static void test_jam_loop_stop(void)
{
	struct jl_end a, b;

	jl_gest = jl_g1;
	jl_record(1500, false);
	jl_take(0, false);
	jl_to(0, 300);
	a = jl_stop();
	jl_take(0, true);
	jl_to(1, 100);
	key(ENG_FN, true);
	jl_step();
	key(ENG_PLAY, true);
	jl_to(1, 1150);
	CHECK(E.playing && !(E.keys >> ENG_PLAY & 1u) && (E.keys >> ENG_FN & 1u) && E.jam.taken == 1u << ENG_FN);
	key(ENG_PLAY, false);
	jl_step();
	key(ENG_FN, false);
	jl_to(1, 1160);
	CHECK(E.playing && E.keys == 0);
	jl_to(2, 300);
	b = jl_stop();
	CHECK(a.mode == ENG_JAM_IDLE && !a.playing && a.keys == 0 && a.wait == 15 && !memcmp(&a, &b, sizeof(a)));
	CHECK(E.jam.lp == 0 && jl_pass == 2 && P.offs == 0);
	jl_step();
	CHECK(E.jam.mode == ENG_JAM_IDLE && !E.playing);
	/* where the vol pair is the stop (it decodes): held 1 s it stops the replay too; let go before, nothing */
	jl_take(0, true);
	E.cfg.pair = true;
	jl_to(1, 100);
	key(ENG_VUP, true);
	key(ENG_VDN, true);
	jl_to(1, 500);
	key(ENG_VDN, false);
	jl_to(1, 700);
	CHECK(E.playing && E.jam.mode == ENG_JAM_PLAY);
	key(ENG_VDN, true);
	jl_to(1, 1190);
	CHECK(E.playing && E.jam.mode == ENG_JAM_PLAY);
	for (int i = 0; i < 20; i++) {
		jl_step();
	}
	CHECK(!E.playing && E.jam.mode == ENG_JAM_IDLE && E.keys == 0);
	key(ENG_VUP, false);
	key(ENG_VDN, false);
	jl_step();
	CHECK(!E.playing && E.keys == 0);
	/* the log holds Function from 300 on; the hand's Play held under it for 1 s is the engine's stop */
	jl_gest = jl_g_wash;
	jl_record(3500, true);
	jl_take(0, true);
	jl_to(0, 400);
	key(ENG_PLAY, true);
	jl_to(0, 1000);
	key(ENG_PLAY, false);
	jl_to(0, 1010);
	CHECK(!E.playing && E.keys == 1u << ENG_FN && E.ctx == 1 && E.jam.taken == 1u << ENG_PLAY);
	E.fn_touched = false; /* (as a hold nothing was pressed in: only whose Function it is keeps it from arming) */
	E.fn_at = E.blk;
	int armed = 0;

	for (int i = 0; i < 1900; i++) {
		jl_step();
		armed += E.off_armed;
	}
	CHECK(!armed && P.offs == 0 && E.jam.mode == ENG_JAM_PLAY && E.keys == 1u << ENG_FN);
	key(ENG_FN, true); /* the hand takes it (held): its own hold arms */
	jl_step();
	jl_step();
	CHECK(E.off_armed && E.jam.taken == (1u << ENG_PLAY | 1u << ENG_FN));
	key(ENG_FN, false);
	jl_step();
	jl_step();
	CHECK(!E.off_armed && P.offs == 0 && E.keys == 0);
	printf("  jam loop: Function + Play held is nothing, tapped in pass 2 it stops as a replay stops; the log's Function never arms the power-off\n");
}

/* A song the hand mixes in while the replay loops: at the next loop point the take cannot loop
 * any more, and the replay is over there with no stop: the music plays on, nothing flashes, the
 * log's keys are let go and every control is the hand's.
 */
static void test_jam_loop_mix(void)
{
	jl_gest = jl_g1;
	jl_record(1500, false);
	jl_take(0, true);
	jl_to(1, 100);
	key(ENG_FWD, true); /* fwd tapped: the next song cued */
	jl_step();
	jl_step();
	jl_step();
	key(ENG_FWD, false);
	for (int k = 0; k < 500 && (k < 2 || E.cue < 0); k++) {
		jl_step();
	}
	CHECK(E.cue >= 0 && E.tl[E.cue].song.lba == LBA(1) && E.jam.mode == ENG_JAM_PLAY);
	CHECK(E.voice[7].ncache == ENG_CACHE_B - 1); /* (the start state for the loop point: in voice 8's last block) */
	key(ENG_FWD, true); /* fwd + Play: take all, a slot a bar */
	jl_step();
	key(ENG_PLAY, true);
	jl_step();
	key(ENG_PLAY, false);
	jl_step();
	key(ENG_FWD, false);
	uint32_t nacks = E.nacks, flashes = E.refusals;
	int i = 0;

	for (; i < 4000 && E.jam.mode == ENG_JAM_PLAY; i++) {
		jl_step();
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.playing && jl_pass == 1 && E.jam.lp == 0 && E.keys == 0 && E.ctx == 0);
	CHECK(E.voice[7].ncache == ENG_CACHE_B && E.voice[7].npath == ENG_CACHE_B - 4);
	CHECK(slot_song(3) == 1 && E.nacks == nacks && E.refusals == flashes);
	bool cut = E.slot[0].cut;

	for (i = 0; i < 3000; i++) { /* on past the loop point: the rest of the slots go, a Track key cuts */
		if (i == 100 || i == 110) {
			key(ENG_T1, i == 100);
		}
		step();
	}
	CHECK(E.playing && E.underruns == 0 && E.slot[0].cut == !cut && slot_song(0) == 1 && E.jam.mode == ENG_JAM_IDLE);
	printf("  jam loop: a song mixed in by the hand: the replay is over at the loop point, the music plays on, the controls live\n");
}

/* The takes that play once with the loop on: one with a song change in it (the same samples as
 * with the loop off, to 100 blocks after its end), one across a tapped tempo.
 */
static void test_jam_loop_once(void)
{
	uint32_t a, b;

	setup(0, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = 0;
	play_from_start();
	run(700);
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_REC);
	for (int i = 0; i < 300; i++) {
		jstep();
	}
	cue_next(1); /* the next song cued and taken: a slot a bar, the first of them by the end */
	take_all(ENG_FWD);
	for (int i = 0; i < 1500; i++) {
		jstep();
	}
	CHECK(slot_song(0) == 0 && slot_song(3) == 1);
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode != ENG_JAM_IDLE; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.lost == 0 && jlog[jlen - 1] == ENG_JE_END);
	jam_items();
	a = jam_replay(0);
	jam_lp_on = true;
	b = jam_replay(0);
	jam_lp_on = false;
	CHECK(a == b && E.jam.mode == ENG_JAM_IDLE && !E.playing && E.jam.ck_bad == 0);
	setup(0, 65536);
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = 0;
	faders(500, 500, 500, 500);
	play_from_start();
	run(700);
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode == ENG_JAM_ARMED; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_REC);
	for (int i = 0; i < 1200; i++) { /* draw: 4 taps of vol+ 400 ms apart, 150 BPM */
		if (i == 100 || i == 120 || i == 170) {
			key(ENG_FN, i != 120);
		}
		if (i >= 200 && i < 1000 && i % 200 < 4) {
			key(ENG_VUP, i % 200 == 0);
			i += 2;
			jstep();
			jstep();
		}
		if (i == 1100) {
			key(ENG_FN, false);
		}
		jstep();
	}
	CHECK(E.tap_bpm == 150u << 16);
	fn_play_tap();
	for (int i = 0; i < 2000 && E.jam.mode != ENG_JAM_IDLE; i++) {
		jstep();
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && jlog[jlen - 1] == ENG_JE_END);
	jam_items();
	jl_take(0, true);
	for (int i = 0; i < 6000 && E.jam.mode == ENG_JAM_PLAY; i++) {
		jl_step();
	}
	CHECK(E.jam.mode == ENG_JAM_IDLE && !E.playing && jl_pass == 0 && E.tap_bpm == 150u << 16 && E.jam.ck_bad == 0);
	printf("  jam loop: a take with a song change (replay %08x %s with the loop off) and one across a tapped tempo play once\n",
	       a, a == b ? "=" : "!=");
}

/* A jam recorded under a clock (a tempo change, Stop, Song Position, Continue) replays from its
 * logged outcomes: every checkpoint matches, with no clock (or another one) at the replay.
 */
static void test_midi_jam(void)
{
	setup(0, 65536);
	E.cfg.live_hz = 1e6f;
	E.jam.blk = jst;
	E.jam.room = true;
	jlen = 0;
	faders(1023, 1023, 1023, 1023);
	run(300);
	daw_set(122.0, E.blk * 2000.0 + 300.0, true, -1);
	for (int b = 0; b < 200; b++) {
		mdstep();
	}
	fn_play_tap(); /* stopped: it records from the next block */
	mdstep();
	CHECK(E.jam.mode == ENG_JAM_REC);
	daw.start_at = (int)daw.i + 5;
	for (int b = 0; b < 1500; b++) {
		mdstep();
	}
	daw_tempo(127.0);
	for (int b = 0; b < 1500; b++) {
		mdstep();
	}
	eng_midi_put(&E, 0xFC, 0, E.blk * 2000u);
	for (int b = 0; b < 100; b++) {
		mdstep();
	}
	eng_midi_put(&E, 0xF2, 16, E.blk * 2000u);
	for (int b = 0; b < 50; b++) {
		mdstep();
	}
	eng_midi_put(&E, 0xFB, 0, E.blk * 2000u);
	for (int b = 0; b < 1200; b++) {
		mdstep();
	}
	daw.on = false; /* the clock goes: back to the lead's */
	for (int b = 0; b < 1200; b++) {
		mdstep();
	}
	fn_play_tap();
	for (int b = 0; b < 10 && E.jam.mode != ENG_JAM_IDLE; b++) {
		jstep();
	}
	uint32_t nt = midi_codes(ENG_JE_TEMPO), nx = midi_codes(ENG_JE_XPORT);

	CHECK(E.jam.mode == ENG_JAM_IDLE && E.jam.lost == 0 && nt >= 20 && nx >= 4);
	jam_items();
	daw_set(90.0, 0.0, false, 7); /* another clock during the replay: ignored */
	daw.on = false;
	jam_replay(0);
	CHECK(E.jam.ck >= 8 && E.jam.ck_bad == 0 && E.jam.late == 0 && E.jam.snap_bad == 0);
	printf("  midi jam: %u tempo + %u transport outcomes, %u checkpoints matched\n", nt, nx,
	       E.jam.ck);
}

int main(int argc, char **argv)
{
	make_songs();
	test_parse();
	test_mix_stream();
	test_underrun();
	test_glide();
	test_snap();
	test_snap_dial();
	test_cut();
	test_vol();
	test_stop_off();
	test_pair_stop();
	test_admission();
	test_setup_speed();
	test_determinism();
	test_beat_clock();
	test_take_all();
	test_pickup();
	test_cue_wrap();
	test_skip_song();
	test_guard_voices();
	test_guard_back();
	test_late_step();
	test_swap();
	test_roll();
	test_eight();
	test_fn_vol();
	test_rest();
	test_rocker_len();
	test_speed_steps();
	test_speed_baked();
	test_speed_baked_place();
	test_speed_baked_rev_wait();
	test_speed_baked_loop();
	test_speed_baked_lands();
	test_loop_move_read();
	test_speed_baked_half();
	test_speed_baked_rev();
	test_speed_baked_end();
	test_speed_baked_rev_turn();
	test_speed_tap_window();
	test_speed_baked_net();
	test_speed_baked_play();
	test_speed_baked_cue();
	test_track_rocker();
	test_rev_loop();
	test_rev_time();
	test_rev_start();
	test_rev_half();
	test_rev_speed();
	test_rev_play_loop();
	test_rev_back();
	test_rev_take();
	test_rev_outside();
	test_brake();
	test_fwd_nothing();
	test_vroute();
	test_brake_refused();
	test_nack_why();
	test_late_window();
	test_random_loops();
	test_fader_traces();
	test_determinism_mix();
	test_fx_bottom();
	test_fx_roles();
	test_fx_macro_glide();
	test_macro_v2();
	test_fx_audit();
	test_cpu_cap();
	test_cpu_model();
	test_triple_taps();
	test_song_end();
	test_song_next();
	test_lofi();
	test_lofi_stems();
	test_half();
	test_mono();
	test_pan();
	test_lofi_brake();
	test_lofi_admission();
	test_guard_trigger();
	test_guard_tape();
	test_fx_admission();
	test_fx_tape();
	test_fx_brep();
	test_fx_guard();
	test_fx_pickup();
	test_layer_pickup();
	test_thaw_ride();
	test_fx_sweeps();
	test_determinism_fx();
	test_chain_record();
	test_chain_order();
	test_chain_clicks();
	test_chain_load();
	test_chain_table();
	test_chance();
	test_determinism_chain();
	test_grain_gone();
	test_grain_admission();
	test_grain_chance();
	test_determinism_grain();
	test_cut_release();
	test_chord_strum();
	test_chord_walk();
	test_pads();
	test_grain_mode();
	test_grain_bank();
	test_grain_first();
	test_grain_acts_lofi();
	test_grain_brake_lift();
	test_bake();
	test_bake_four();
	test_bake_speed();
	test_bake_start();
	test_bake_place();
	test_bake_catch();
	test_bake_catch_ends();
	test_bake_movers();
	test_lofi_resample();
	test_guard_speed();
	test_bake_down();
	test_bake_ring_order();
	test_bake_ring_rung();
	test_bake_dip_ask();
	test_bake_step_wait();
	test_bake_ring_pair();
	test_bake_land();
	test_bake_guard_hold();
	test_bake_guard_out();
	test_bake_speed_tracks();
	test_speed_baked_lands_wash();
	test_bake_freeze_hold();
	test_bake_level_edge();
	test_bake_speed_freeze();
	test_speed_baked_brake();
	test_speed_in_brake();
	test_speed_home_in_ride();
	test_stop_back();
	test_reset_speed();
	test_speed_baked_guard();
	test_speed_baked_tap_tempo();
	test_speed_baked_add();
	test_speed_baked_take();
	test_take_all_whole();
	test_roll_refused_once();
	test_speed_baked_notes();
	test_bake_speed_ride();
	test_bake_ring_again();
	test_bake_orders();
	test_bake_ride();
	test_bake_ride_ring();
	test_bake_dip_loop();
	test_bake_pull();
	test_bake_pull_spike();
	test_bake_pull_fn_up();
	test_bake_pull_ease();
	test_bake_drift();
	test_bake_mover_cost();
	test_bake_mover_room();
	test_bake_mover_pan();
	test_retime();
	test_roll_slip();
	test_bake_stall();
	test_bake_ring_rest();
	test_bake_ladder();
	test_bake_guard();
	test_bake_guard_room();
	test_bake_guard_hand();
	test_bake_model();
	test_bake_layer();
	test_bake_two_sounds();
	test_bake_scene_seam();
	test_bake_fwd();
	test_bake_route();
	test_bake_song_change();
	test_bake_mix_in();
	test_bake_scene();
	test_bake_keep();
	test_bake_own();
	test_grain_latch();
	test_grain_up();
	test_grain_cloud();
	test_grain_cue();
	test_grain_stems();
	test_grain_hold();
	test_grain_hold_out();
	test_loop_let_go();
	test_loop_block_end();
	test_grain_soup();
	test_grain_chords_inert();
	test_gloop();
	test_gl_grain();
	test_chord_sustain();
	test_chord_arp();
	test_chord_rate();
	test_chord_ratchet();
	test_chord_bend();
	test_chord_filter();
	test_chord_keys();
	test_chord_layout();
	test_chord_phrase();
	test_chord_rocker_first();
	test_chord_guard();
	test_guard_chord_tail();
	test_chord_revoice_release();
	test_chord_release_queued();
	test_chord_pad_cap();
	test_rest_skip();
	test_chord_replaces();
	test_chord_source();
	test_chord_notes();
	test_chord_notes_modes();
	test_studio_song(argc > 1 ? argv[1] : "vectors");
	test_determinism_chords();
	test_lane_record();
	test_lane_phase();
	test_lane_zipper();
	test_lane_follower();
	test_lane_sources();
	test_draw();
	test_draw_throws();
	test_set_settings();
	test_scenes();
	test_song_uid();
	test_scene_refused();
	test_scene_step_wait();
	test_scene_state();
	test_rev_scene();
	test_scene_take_modes();
	test_role_swap();
	test_lane_bind_more();
	test_snapback();
	test_jam_replay();
	test_jam_bk();
	test_jam_spd();
	test_jam_release();
	test_jam_chord_settings();
	test_jam_size();
	test_jam_overflow();
	test_mrec();
	test_mrec_refuse_gap();
	test_overdub();
	test_live();
	test_midi_clock();
	test_midi_transport();
	test_midi_jam();
	test_jam_loop();
	test_jam_loop_rev();
	test_jam_loop_hand();
	test_jam_loop_speed();
	test_jam_loop_wash();
	test_jam_loop_stop();
	test_jam_loop_mix();
	test_jam_loop_once();
	test_ratio_bits();
	bench();
	CHECK(forced_all + E.spd_forced == forced_meant);
	printf("test_engine: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
