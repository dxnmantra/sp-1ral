/*
 * sp-1ll IMA-ADPCM codec, see adpcm.h. Tables and the quantizer are the IMA (DVI) ADPCM
 * algorithm; the block layout is CONTRACTS §12.3.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "adpcm.h"

static const int16_t step_tab[89] = {
	7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
	25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
	88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,
	307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
	1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
	3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487,
	12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

static const int8_t idx_tab[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

/* one nibble applied to (pred, idx) */
static inline void step(int *pred, int *idx, int code)
{
	int s = step_tab[*idx], d = s >> 3;

	if (code & 4) {
		d += s;
	}
	if (code & 2) {
		d += s >> 1;
	}
	if (code & 1) {
		d += s >> 2;
	}
	*pred += code & 8 ? -d : d;
	*pred = *pred > 32767 ? 32767 : *pred < -32768 ? -32768 : *pred;
	*idx += idx_tab[code & 7];
	*idx = *idx < 0 ? 0 : *idx > 88 ? 88 : *idx;
}

int adpcm_decode(const uint8_t *blk, int16_t *out)
{
	int pred[2], idx[2];

	for (int c = 0; c < 2; c++) {
		pred[c] = (int16_t)(blk[4 * c] | blk[4 * c + 1] << 8);
		idx[c] = blk[4 * c + 2];
		if (idx[c] > 88) {
			return -1;
		}
		out[c] = (int16_t)pred[c];
	}
	for (int k = 0; k < ADPCM_FRAMES - 1; k++) {
		uint8_t b = blk[8 + k];

		step(&pred[0], &idx[0], b & 15);
		step(&pred[1], &idx[1], b >> 4);
		out[2 * (k + 1)] = (int16_t)pred[0];
		out[2 * (k + 1) + 1] = (int16_t)pred[1];
	}
	return 0;
}

/* Encode channel c of `in` from start index i0: nibbles into codes[504], returns the squared
 * error, *end = the step index after the last frame.
 */
static int64_t enc_chan(const int16_t *in, int c, int i0, uint8_t *codes, int *end)
{
	int pred = in[c], idx = i0;
	int64_t err = 0;

	for (int k = 1; k < ADPCM_FRAMES; k++) {
		int diff = in[2 * k + c] - pred, code = 0, s = step_tab[idx];

		if (diff < 0) {
			code = 8;
			diff = -diff;
		}
		if (diff >= s) {
			code |= 4;
			diff -= s;
		}
		if (diff >= s >> 1) {
			code |= 2;
			diff -= s >> 1;
		}
		if (diff >= s >> 2) {
			code |= 1;
		}
		step(&pred, &idx, code);
		codes[k - 1] = (uint8_t)code;
		int64_t e = in[2 * k + c] - pred;

		err += e * e;
	}
	*end = idx;
	return err;
}

void adpcm_encode(const int16_t *in, uint8_t *blk, uint8_t idx[2])
{
	uint8_t best[2][ADPCM_FRAMES - 1], codes[ADPCM_FRAMES - 1];

	for (int c = 0; c < 2; c++) {
		int64_t best_err = -1;
		int best_i0 = 0, best_end = 0;

		for (int d = -4; d <= 4; d += 2) {
			int i0 = idx[c] + d, end;

			i0 = i0 < 0 ? 0 : i0 > 88 ? 88 : i0;
			int64_t e = enc_chan(in, c, i0, codes, &end);

			if (best_err < 0 || e < best_err) {
				best_err = e;
				best_i0 = i0;
				best_end = end;
				for (int k = 0; k < ADPCM_FRAMES - 1; k++) {
					best[c][k] = codes[k];
				}
			}
		}
		blk[4 * c] = (uint8_t)in[c];
		blk[4 * c + 1] = (uint8_t)((uint16_t)in[c] >> 8);
		blk[4 * c + 2] = (uint8_t)best_i0;
		blk[4 * c + 3] = 0;
		idx[c] = (uint8_t)best_end;
	}
	for (int k = 0; k < ADPCM_FRAMES - 1; k++) {
		blk[8 + k] = (uint8_t)(best[0][k] | best[1][k] << 4);
	}
}
