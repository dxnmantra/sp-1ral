/*
 * Host test for the sp-1ll engine core (engine.c): a 4-stem song made here with the ADPCM
 * encoder, a port that answers reads after a set number of audio blocks, and checks for
 * mixing, ADPCM streaming, the layer-switch glide landing on 1/16, snap timing and the late
 * window, cut latency in blocks, the vol pair window, stop / exit gate, admission and
 * bit-identical determinism.
 * Run: apps/sp-1ll/engine/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#define SECS   12
#define FRAMES (SECS * ENG_RATE)
#define SBLK   ((FRAMES + ENG_FPB - 1) / ENG_FPB)
#define LBA0   20000 /* the song's first block on the "card" */

static uint8_t img[(1 + 4 * SBLK) * 512];
static int16_t ref[4][SBLK * ENG_FPB * 2]; /* decoded stems */

static void le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* Stem n: a distinct saw per channel, plus noise; then encode and keep the decode. */
static void make_song(void)
{
	static int16_t pcm[ENG_FPB * 2];
	uint32_t x = 2463534242u;
	uint8_t *h = img;

	memcpy(h, "SP1LSNG1", 8);
	h[8] = 1;
	le32(h + 12, ENG_RATE);
	le32(h + 16, FRAMES);
	le32(h + 20, 120u << 16);
	le32(h + 24, 0);
	h[28] = 4;
	h[31] = 0x01; /* grid */
	for (int n = 0; n < 4; n++) {
		uint8_t idx[2] = {0, 0};

		le32(h + 48 + 16 * n, 1 + (uint32_t)n * SBLK);
		le32(h + 52 + 16 * n, SBLK);
		h[56 + 16 * n] = (uint8_t)n;
		for (int b = 0; b < SBLK; b++) {
			for (int f = 0; f < ENG_FPB; f++) {
				int t = b * ENG_FPB + f;

				x ^= x << 13;
				x ^= x >> 17;
				x ^= x << 5;
				int s = t < FRAMES ? ((t * (40 + 17 * n)) % 4000 - 2000) * 4 +
							     (int)(x >> 24) - 128
						   : 0;

				pcm[2 * f] = (int16_t)s;
				pcm[2 * f + 1] = (int16_t)(-s / 2);
			}
			uint8_t *blk = img + 512 * (1 + n * SBLK + b);

			adpcm_encode(pcm, blk, idx);
			adpcm_decode(blk, &ref[n][b * ENG_FPB * 2]);
		}
	}
	le32(h + 508, eng_crc32(h, 508));
}

/* The port: one read in flight, answered `lat` blocks later (0 = before the next block). */
struct tport {
	struct eng *e;
	int lat, due;
	uint32_t lba, n;
	uint8_t *dst;
	bool busy, playing;
	int play_calls, offs, bad;
};

static void p_read(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst)
{
	struct tport *p = ctx;

	p->bad += p->busy || n == 0 || n > ENG_READ_MAX || lba < LBA0 + 1 ||
		  lba + n > LBA0 + 1 + 4 * SBLK;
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

static void setup(int lat, uint32_t speed_q16)
{
	struct eng_cfg c;
	struct eng_song s;

	eng_cfg_default(&c);
	c.speed_q16 = speed_q16;
	memset(&P, 0, sizeof(P));
	P.e = &E;
	P.lat = lat;
	eng_init(&E, &c, &(struct eng_port){.ctx = &P, .read = p_read, .playing = p_playing,
					    .poweroff = p_off});
	CHECK(eng_song_parse(img, LBA0, 1 + 4 * SBLK, &s) == 0);
	eng_load(&E, &s);
}

static void step(void)
{
	if (P.busy && P.due-- <= 0) {
		memcpy(P.dst, img + 512 * (P.lba - LBA0), 512 * P.n);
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

	CHECK(eng_song_parse(img, LBA0, 1 + 4 * SBLK, &s) == 0);
	CHECK(s.frames == FRAMES && s.bpm == 120u << 16 && s.stem[3].lba == LBA0 + 1 + 3 * SBLK);
	CHECK(s.stem[0].gain == 1.0f);
	memcpy(bad, img, 512);
	bad[100] ^= 1;
	CHECK(eng_song_parse(bad, LBA0, 1 + 4 * SBLK, &s) != 0); /* crc */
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

			bad0 += out[2 * i] != expect((float)ref[0][2 * f]) ||
				out[2 * i + 1] != expect((float)ref[0][2 * f + 1]);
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
				l += (float)ref[n][2 * f];
				r += (float)ref[n][2 * f + 1];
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
	run(100);
	key(ENG_PLAY, true);
	run(2000);
	CHECK(E.underruns > 0);
	CHECK(E.voice[0].ipos == E.S && E.voice[3].ipos == E.S); /* in sync */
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
			CHECK(E.la == 288000 && E.lz == 288000 + 24000);
		} else {
			CHECK(!E.loop_on && E.npend == 1);
			while (!E.loop_on && E.M < 300000) {
				step();
			}
			CHECK(E.loop_on && E.la == 294000 && E.lz == 318000);
		}
		key(ENG_PLAY, false); /* tap: latches */
		run(2);
		CHECK(E.loop_on && E.loop_latch);
		run(30 * 500 / 2); /* 30 loop passes */
		CHECK(E.S >= E.la && E.S < E.lz);
		CHECK(E.voice[0].ipos == E.S);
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
	key(ENG_VUP, true);
	run(30);
	key(ENG_VUP, false);
	run(100);
	CHECK(E.loop_e == 1 && E.lz - E.la == 48000);
	key(ENG_PLAY, false); /* hold: momentary */
	step();
	CHECK(!E.loop_on);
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
	run(200); /* held: momentary cuts */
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
	key(ENG_VDN, true);
	run(30);
	key(ENG_VDN, false);
	run(5);
	key(ENG_T1, false);
	run(5);
	CHECK(E.nacks == 1 && !E.slot[0].half);
	eng_post_io(&E, (struct eng_ev){.type = ENG_EV_RATE, .v = 1300});
	key(ENG_T1, true);
	key(ENG_VDN, true);
	run(30);
	key(ENG_VDN, false);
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
		key(ENG_VUP, true);
		run(30);
		key(ENG_VUP, false);
		run(50); /* setup held 160 ms in all */
		key(ENG_T3, false);
		run(500);
	}
	CHECK(!E.slot[2].rev && E.voice[2].ipos == E.S);
	CHECK(E.underruns == 0 && P.bad == 0);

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

int main(void)
{
	make_song();
	test_parse();
	test_mix_stream();
	test_underrun();
	test_glide();
	test_snap();
	test_cut();
	test_vol();
	test_stop_off();
	test_admission();
	test_setup_speed();
	test_determinism();
	printf("test_engine: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
