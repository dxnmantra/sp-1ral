/*
 * sp-1ll IMA-ADPCM codec, see adpcm.h. Tables and the quantizer are the IMA (DVI) ADPCM
 * algorithm; the block layout is CONTRACTS §12.3.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "adpcm.h"

#if defined(__ARM_FEATURE_SAT)
#include <arm_acle.h>
#define SAT16(x) __ssat((x), 16) /* the same clamp, one instruction */
#else
#define SAT16(x) ((x) > 32767 ? 32767 : (x) < -32768 ? -32768 : (x))
#endif

#define STEPS(X) \
	X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(16) X(17) \
	X(19) X(21) X(23) X(25) X(28) X(31) X(34) X(37) X(41) X(45) \
	X(50) X(55) X(60) X(66) X(73) X(80) X(88) X(97) X(107) X(118) \
	X(130) X(143) X(157) X(173) X(190) X(209) X(230) X(253) X(279) X(307) \
	X(337) X(371) X(408) X(449) X(494) X(544) X(598) X(658) X(724) X(796) \
	X(876) X(963) X(1060) X(1166) X(1282) X(1411) X(1552) X(1707) X(1878) X(2066) \
	X(2272) X(2499) X(2749) X(3024) X(3327) X(3660) X(4026) X(4428) X(4871) X(5358) \
	X(5894) X(6484) X(7132) X(7845) X(8630) X(9493) X(10442) X(11487) X(12635) X(13899) \
	X(15289) X(16818) X(18500) X(20350) X(22385) X(24623) X(27086) X(29794) X(32767)
#define STEP(s) s,
static const int16_t step_tab[89] = {STEPS(STEP)};

/* The decoder's tables: d for (step index, code & 7), and the next step index */
#define DROW(s) {(s) >> 3, ((s) >> 3) + ((s) >> 2), ((s) >> 3) + ((s) >> 1),                      \
		 ((s) >> 3) + ((s) >> 1) + ((s) >> 2), ((s) >> 3) + (s), ((s) >> 3) + (s) + ((s) >> 2), \
		 ((s) >> 3) + (s) + ((s) >> 1), ((s) >> 3) + (s) + ((s) >> 1) + ((s) >> 2)},
static const uint16_t d_tab[89][8] = {STEPS(DROW)};
#define CL(i) ((i) < 0 ? 0 : (i) > 88 ? 88 : (i))
#define NROW(i) {CL((i) - 1), CL((i) - 1), CL((i) - 1), CL((i) - 1), CL((i) + 2), CL((i) + 4),   \
		 CL((i) + 6), CL((i) + 8)},
#define NROW10(i) NROW(i) NROW(i + 1) NROW(i + 2) NROW(i + 3) NROW(i + 4) NROW(i + 5) NROW(i + 6) \
	NROW(i + 7) NROW(i + 8) NROW(i + 9)
static const uint8_t n_tab[89][8] = {NROW10(0) NROW10(10) NROW10(20) NROW10(30) NROW10(40)
				     NROW10(50) NROW10(60) NROW10(70) NROW(80) NROW(81) NROW(82)
				     NROW(83) NROW(84) NROW(85) NROW(86) NROW(87) NROW(88)};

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
	int p0 = pred[0], p1 = pred[1];
	const uint16_t *d0 = d_tab[idx[0]], *d1 = d_tab[idx[1]];
	const uint8_t *n0 = n_tab[idx[0]], *n1 = n_tab[idx[1]];

	/* step() by table: the same d and index, a load each */
	for (int k = 0; k < ADPCM_FRAMES - 1; k++) {
		unsigned b = blk[8 + k], c0 = b & 7u, c1 = b >> 4 & 7u;
		int a = d0[c0], z = d1[c1];

		p0 += b & 8u ? -a : a;
		p1 += b & 0x80u ? -z : z;
		p0 = SAT16(p0);
		p1 = SAT16(p1);
		d0 = d_tab[n0[c0]];
		n0 = n_tab[n0[c0]];
		d1 = d_tab[n1[c1]];
		n1 = n_tab[n1[c1]];
		out[2 * (k + 1)] = (int16_t)p0;
		out[2 * (k + 1) + 1] = (int16_t)p1;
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
