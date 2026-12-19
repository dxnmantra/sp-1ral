/*
 * Host test for apps/sp-1ll/engine/adpcm.c against the shared vectors (gen_vectors.py):
 * encode = vectors/adpcm_enc.bin byte for byte, decode = vectors/adpcm_dec.bin, the
 * round-trip error of a sine stays small, a bad step index is refused.
 * Run: apps/sp-1ll/engine/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "adpcm.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

#define FRAMES 1133
#define BLOCKS 3

static int16_t in[BLOCKS * ADPCM_FRAMES * 2];

static void signal(void) /* gen_vectors.py signal() */
{
	uint32_t x = 2463534242u;

	for (int f = 0; f < FRAMES; f++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		int l = ((f * 97) % 2000 - 1000) * 30 + (int)((x >> 20) & 1023) - 512;

		in[2 * f] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
		in[2 * f + 1] = f < 300 ? ((f / 7) % 2 == 0 ? 32767 : -32768) : (int16_t)(x >> 16);
	}
}

static size_t load(const char *dir, const char *name, void *buf, size_t max)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE *f = fopen(path, "rb");

	if (!f) {
		return 0;
	}
	size_t n = fread(buf, 1, max, f);

	fclose(f);
	return n;
}

int main(int argc, char **argv)
{
	static uint8_t enc[BLOCKS * ADPCM_BLOCK], want[BLOCKS * ADPCM_BLOCK + 1];
	static int16_t dec[BLOCKS * ADPCM_FRAMES * 2], want_dec[BLOCKS * ADPCM_FRAMES * 2 + 1];
	const char *dir = argc > 1 ? argv[1] : "vectors";
	uint8_t idx[2] = {0, 0};

	signal();
	for (int b = 0; b < BLOCKS; b++) {
		adpcm_encode(in + b * ADPCM_FRAMES * 2, enc + b * ADPCM_BLOCK, idx);
	}
	CHECK(load(dir, "adpcm_enc.bin", want, sizeof(want)) == sizeof(enc));
	CHECK(memcmp(enc, want, sizeof(enc)) == 0);
	for (int b = 0; b < BLOCKS; b++) {
		CHECK(adpcm_decode(enc + b * ADPCM_BLOCK, dec + b * ADPCM_FRAMES * 2) == 0);
	}
	CHECK(load(dir, "adpcm_dec.bin", want_dec, sizeof(want_dec)) == sizeof(dec));
	CHECK(memcmp(dec, want_dec, sizeof(dec)) == 0);

	/* frame 0 of every block is exact (self-contained blocks: random access) */
	for (int b = 0; b < BLOCKS; b++) {
		CHECK(dec[b * ADPCM_FRAMES * 2] == in[b * ADPCM_FRAMES * 2]);
		CHECK(dec[b * ADPCM_FRAMES * 2 + 1] == in[b * ADPCM_FRAMES * 2 + 1]);
	}

	/* a 440 Hz sine at -6 dBFS: round-trip SNR >= 25 dB after the first block */
	static int16_t s[4 * ADPCM_FRAMES * 2], d[ADPCM_FRAMES * 2];
	uint8_t blk[ADPCM_BLOCK];
	double sig = 0, err = 0;

	for (int f = 0; f < 4 * ADPCM_FRAMES; f++) {
		s[2 * f] = s[2 * f + 1] = (int16_t)(16384 * sin(2 * M_PI * 440 * f / 48000.0));
	}
	idx[0] = idx[1] = 0;
	for (int b = 0; b < 4; b++) {
		adpcm_encode(s + b * ADPCM_FRAMES * 2, blk, idx);
		CHECK(adpcm_decode(blk, d) == 0);
		for (int k = 0; b && k < ADPCM_FRAMES * 2; k++) {
			double e = d[k] - s[b * ADPCM_FRAMES * 2 + k];

			sig += (double)s[b * ADPCM_FRAMES * 2 + k] * s[b * ADPCM_FRAMES * 2 + k];
			err += e * e;
		}
	}
	CHECK(10 * log10(sig / err) >= 25);

	/* the greedy encoder, a frame at a time = the Python twin's vector; the tail as silence */
	static uint8_t g[BLOCKS * ADPCM_BLOCK], want_g[BLOCKS * ADPCM_BLOCK + 1];
	struct adpcm_enc es = {0};
	int done = 0;

	for (int f = 0; f < BLOCKS * ADPCM_FRAMES; f++) {
		done += adpcm_enc_frame(&es, g + (f / ADPCM_FRAMES) * ADPCM_BLOCK,
					f < FRAMES ? in[2 * f] : 0, f < FRAMES ? in[2 * f + 1] : 0);
	}
	CHECK(done == BLOCKS && es.k == 0);
	CHECK(load(dir, "adpcm_greedy.bin", want_g, sizeof(want_g)) == sizeof(g));
	CHECK(memcmp(g, want_g, sizeof(g)) == 0);
	for (int b = 0; b < BLOCKS; b++) {
		CHECK(adpcm_decode(g + b * ADPCM_BLOCK, dec) == 0);
	}
	/* the device's path: runs of 96 frames (and odd ones), stopping at each block's end */
	static int16_t pad[BLOCKS * ADPCM_FRAMES * 2];

	memcpy(pad, in, sizeof(int16_t) * 2 * FRAMES);
	memset(g, 0xAA, sizeof(g));
	es = (struct adpcm_enc){0};
	for (int f = 0, i = 0, n; f < BLOCKS * ADPCM_FRAMES; f += n, i++) {
		int want = i % 3 ? 96 : 7;

		want = want < BLOCKS * ADPCM_FRAMES - f ? want : BLOCKS * ADPCM_FRAMES - f;
		n = adpcm_enc_run(&es, g + (f / ADPCM_FRAMES) * ADPCM_BLOCK, pad + 2 * f, want);
		CHECK(n > 0 && n <= want);
	}
	CHECK(es.k == 0 && memcmp(g, want_g, sizeof(g)) == 0);

	/* the decode in parts (the device's, as a voice plays): the same samples as one decode */
	for (int b = 0; b < BLOCKS; b++) {
		static int16_t part[ADPCM_FRAMES * 2];
		struct adpcm_dec ds;

		memset(part, 0x55, sizeof(part));
		CHECK(adpcm_dec_start(&ds, enc + b * ADPCM_BLOCK, part) == 0 && ds.k == 1);
		for (int upto = 1 + b % 7; ds.k < ADPCM_FRAMES; upto += 1 + (upto * 31 + b) % 97) {
			adpcm_dec_run(&ds, enc + b * ADPCM_BLOCK, part, upto);
			CHECK(ds.k == (upto < ADPCM_FRAMES ? (upto > 1 ? upto : 1) : ADPCM_FRAMES));
			adpcm_dec_run(&ds, enc + b * ADPCM_BLOCK, part, upto - 3); /* behind: nothing */
		}
		CHECK(memcmp(part, want_dec + b * ADPCM_FRAMES * 2, sizeof(part)) == 0);
	}

	blk[2] = 89; /* bad step index */
	CHECK(adpcm_dec_start(&(struct adpcm_dec){0}, blk, d) == -1);
	CHECK(adpcm_decode(blk, d) == -1);

	printf("%s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails != 0;
}
