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

/* The decoder's one table: for (step index, code) the step d with the code's sign, x 256, + the
 * next step index: a load a nibble gives both.
 */
#define ISTEPS(X) \
	X(0, 7) X(1, 8) X(2, 9) X(3, 10) X(4, 11) X(5, 12) X(6, 13) X(7, 14) \
	X(8, 16) X(9, 17) X(10, 19) X(11, 21) X(12, 23) X(13, 25) X(14, 28) X(15, 31) \
	X(16, 34) X(17, 37) X(18, 41) X(19, 45) X(20, 50) X(21, 55) X(22, 60) X(23, 66) \
	X(24, 73) X(25, 80) X(26, 88) X(27, 97) X(28, 107) X(29, 118) X(30, 130) X(31, 143) \
	X(32, 157) X(33, 173) X(34, 190) X(35, 209) X(36, 230) X(37, 253) X(38, 279) X(39, 307) \
	X(40, 337) X(41, 371) X(42, 408) X(43, 449) X(44, 494) X(45, 544) X(46, 598) X(47, 658) \
	X(48, 724) X(49, 796) X(50, 876) X(51, 963) X(52, 1060) X(53, 1166) X(54, 1282) X(55, 1411) \
	X(56, 1552) X(57, 1707) X(58, 1878) X(59, 2066) X(60, 2272) X(61, 2499) X(62, 2749) X(63, 3024) \
	X(64, 3327) X(65, 3660) X(66, 4026) X(67, 4428) X(68, 4871) X(69, 5358) X(70, 5894) X(71, 6484) \
	X(72, 7132) X(73, 7845) X(74, 8630) X(75, 9493) X(76, 10442) X(77, 11487) X(78, 12635) X(79, 13899) \
	X(80, 15289) X(81, 16818) X(82, 18500) X(83, 20350) X(84, 22385) X(85, 24623) X(86, 27086) X(87, 29794) \
	X(88, 32767)
#define QD(s, c) (((s) >> 3) + ((c) & 4 ? (s) : 0) + ((c) & 2 ? (s) >> 1 : 0) + ((c) & 1 ? (s) >> 2 : 0))
#define QE(i, s, c) \
	(((c) & 8 ? -QD(s, c) : QD(s, c)) * 256 + CL((i) + ((c) & 4 ? 2 * ((c) & 3) + 2 : -1)))
#define QROW(i, s) \
	{QE(i, s, 0), QE(i, s, 1), QE(i, s, 2), QE(i, s, 3), QE(i, s, 4), QE(i, s, 5), QE(i, s, 6),   \
	 QE(i, s, 7), QE(i, s, 8), QE(i, s, 9), QE(i, s, 10), QE(i, s, 11), QE(i, s, 12),             \
	 QE(i, s, 13), QE(i, s, 14), QE(i, s, 15)},
static const int32_t q_tab[89][16] = {ISTEPS(QROW)};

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

int adpcm_dec_start(struct adpcm_dec *s, const uint8_t *blk, int16_t *out)
{
	for (int c = 0; c < 2; c++) {
		if (blk[4 * c + 2] > 88) {
			return -1;
		}
		s->p[c] = (int16_t)(blk[4 * c] | blk[4 * c + 1] << 8);
		s->i[c] = blk[4 * c + 2];
		out[c] = s->p[c];
	}
	s->k = 1;
	return 0;
}

void adpcm_dec_run(struct adpcm_dec *s, const uint8_t *blk, int16_t *out, int upto)
{
	int p0 = s->p[0], p1 = s->p[1];
	const int32_t *r0 = q_tab[s->i[0]], *r1 = q_tab[s->i[1]];
	int k = s->k - 1;

	upto = upto > ADPCM_FRAMES ? ADPCM_FRAMES : upto;
	/* step() by table: the same d and index, one load a nibble */
	for (; k < upto - 1; k++) {
		unsigned b = blk[8 + k];
		int32_t a = r0[b & 15u], z = r1[b >> 4];

		p0 += a >> 8;
		p1 += z >> 8;
		p0 = SAT16(p0);
		p1 = SAT16(p1);
		r0 = q_tab[a & 0xFF];
		r1 = q_tab[z & 0xFF];
		out[2 * (k + 1)] = (int16_t)p0;
		out[2 * (k + 1) + 1] = (int16_t)p1;
	}
	if (k + 1 > s->k) {
		s->p[0] = (int16_t)p0;
		s->p[1] = (int16_t)p1;
		s->i[0] = (uint8_t)((r0 - q_tab[0]) / 16);
		s->i[1] = (uint8_t)((r1 - q_tab[0]) / 16);
		s->k = (uint16_t)(k + 1);
	}
}

void adpcm_dec_run1(struct adpcm_dec *s, const uint8_t *blk, int16_t *out, int upto)
{
	int p0 = s->p[0];
	const int32_t *r0 = q_tab[s->i[0]];
	int k = s->k - 1;

	upto = upto > ADPCM_FRAMES ? ADPCM_FRAMES : upto;
	if (k + 1 == 1 && upto > 1) {
		out[1] = out[0]; /* frame 0 (the header's): the left */
	}
	for (; k < upto - 1; k++) {
		int32_t a = r0[blk[8 + k] & 15u];

		p0 += a >> 8;
		p0 = SAT16(p0);
		r0 = q_tab[a & 0xFF];
		out[2 * (k + 1)] = out[2 * (k + 1) + 1] = (int16_t)p0;
	}
	if (k + 1 > s->k) {
		s->p[0] = s->p[1] = (int16_t)p0;
		s->i[0] = s->i[1] = (uint8_t)((r0 - q_tab[0]) / 16);
		s->k = (uint16_t)(k + 1);
	}
}

int adpcm_decode(const uint8_t *blk, int16_t *out)
{
	struct adpcm_dec s;

	if (adpcm_dec_start(&s, blk, out)) {
		return -1;
	}
	adpcm_dec_run(&s, blk, out, ADPCM_FRAMES);
	return 0;
}

/* Encode channel c of `in` from start index i0: nibbles into codes[504], returns the squared
 * error, *end = the step index after the last frame.
 */
/* One sample x quantized from (pred, idx), both updated: its nibble. */
static inline int enc_nib(int *pred, int *idx, int x)
{
	int diff = x - *pred, code = 0, s = step_tab[*idx];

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
	step(pred, idx, code);
	return code;
}

/* enc_nib() by the decoder's tables (the same d and next index, a load each): the greedy
 * encoder's inner step, state in registers.
 */
#define ENC1(p, i, x, code)                                                     \
	do {                                                                    \
		int s_ = step_tab[i], d_ = (x) - (p);                           \
		code = 0;                                                       \
		if (d_ < 0) {                                                   \
			code = 8;                                               \
			d_ = -d_;                                               \
		}                                                               \
		if (d_ >= s_) {                                                 \
			code |= 4;                                              \
			d_ -= s_;                                               \
		}                                                               \
		s_ >>= 1;                                                       \
		if (d_ >= s_) {                                                 \
			code |= 2;                                              \
			d_ -= s_;                                               \
		}                                                               \
		code |= d_ >= s_ >> 1;                                          \
		int a_ = d_tab[i][code & 7];                                    \
		p += code & 8 ? -a_ : a_;                                       \
		p = SAT16(p);                                                   \
		i = n_tab[i][code & 7];                                         \
	} while (0)

int adpcm_enc_run(struct adpcm_enc *s, uint8_t *blk, const int16_t *in, int n)
{
	int k = s->k, m = ADPCM_FRAMES - k < n ? ADPCM_FRAMES - k : n, f = 0;
	int p0 = s->pred[0], p1 = s->pred[1], i0 = s->idx[0], i1 = s->idx[1];

	if (k == 0 && m) { /* the header: frame 0 exact, the carried step index */
		blk[0] = (uint8_t)in[0];
		blk[1] = (uint8_t)((uint16_t)in[0] >> 8);
		blk[2] = (uint8_t)i0;
		blk[3] = 0;
		blk[4] = (uint8_t)in[1];
		blk[5] = (uint8_t)((uint16_t)in[1] >> 8);
		blk[6] = (uint8_t)i1;
		blk[7] = 0;
		p0 = in[0];
		p1 = in[1];
		f = k = 1;
	}
	const int16_t *x = in + 2 * f, *end = in + 2 * m;
	uint8_t *o = blk + 7 + k;

	k += m - f;
	for (; x < end; x += 2) {
		int c0, c1;

		ENC1(p0, i0, x[0], c0);
		ENC1(p1, i1, x[1], c1);
		*o++ = (uint8_t)(c0 | c1 << 4);
	}
	s->pred[0] = p0;
	s->pred[1] = p1;
	s->idx[0] = (uint8_t)i0;
	s->idx[1] = (uint8_t)i1;
	s->k = (uint16_t)(k == ADPCM_FRAMES ? 0 : k);
	return m;
}

bool adpcm_enc_frame(struct adpcm_enc *s, uint8_t *blk, int16_t l, int16_t r)
{
	const int16_t x[2] = {l, r};

	(void)adpcm_enc_run(s, blk, x, 1);
	return s->k == 0;
}

static int64_t enc_chan(const int16_t *in, int c, int i0, uint8_t *codes, int *end)
{
	int pred = in[c], idx = i0;
	int64_t err = 0;

	for (int k = 1; k < ADPCM_FRAMES; k++) {
		int code = enc_nib(&pred, &idx, in[2 * k + c]);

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
