/*
 * sp-1ll IMA-ADPCM 4-bit stereo, one self-contained 512-byte block per 505 frames
 * (CONTRACTS §12.3). Plain C, no Zephyr: the device engine, the host tools and the tests
 * share it. JS twin: tools/web/sp-1ll/adpcm.mjs, Python twin: tools/sprl_song.py; all three
 * must match apps/sp-1ll/engine/tests/vectors byte for byte.
 *
 * Block: bytes 0-3 left (int16 predictor = frame 0, u8 step index, u8 0), bytes 4-7 right,
 * bytes 8..511: byte k = frame k + 1, low nibble left, high nibble right.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_ADPCM_H_
#define SP1LL_ADPCM_H_

#include <stdbool.h>
#include <stdint.h>

#define ADPCM_BLOCK  512
#define ADPCM_FRAMES 505

/* One block -> 505 interleaved stereo frames (L, R). 0, or -1 for a bad step index. */
int adpcm_decode(const uint8_t *blk, int16_t *out);

/* The same decode in parts (the device decodes a block as it plays it, never all 505 frames
 * in one audio block): start = the header (frame 0, k = 1; -1 for a bad step index), run =
 * frames k .. upto - 1 into out (nothing when upto <= k). The samples equal adpcm_decode's.
 */
struct adpcm_dec {
	int16_t p[2];
	uint8_t i[2];
	uint16_t k; /* frames decoded */
};
int adpcm_dec_start(struct adpcm_dec *s, const uint8_t *blk, int16_t *out);
void adpcm_dec_run(struct adpcm_dec *s, const uint8_t *blk, int16_t *out, int upto);
/* run for a mono stem (CONTRACTS §12.2 header byte 197: its blocks carry L = R): the left
 * channel only, written to both; equal to run's output when the channels are equal.
 */
void adpcm_dec_run1(struct adpcm_dec *s, const uint8_t *blk, int16_t *out, int upto);

/* 505 interleaved stereo frames -> one block. `idx` (2 entries, L then R) is the step
 * index the previous block of this stem ended on (0, 0 for the first block); updated to the
 * one this block ends on. Best of 5 start indices per channel (idx - 4 .. idx + 4, step 2,
 * least squared error; ties to the first).
 */
void adpcm_encode(const int16_t *in, uint8_t *blk, uint8_t idx[2]);

/* The greedy encoder (the device's master record), one stereo frame at a time: no search, the
 * step index carried from block to block (0, 0 at the start). Frame 0 of a block is its
 * header (bytes 3 and 7 written 0). true = this frame completed the block. Python twin:
 * sprl_song.encode_greedy (vectors/adpcm_greedy.bin).
 */
struct adpcm_enc {
	int32_t pred[2];
	uint8_t idx[2];
	uint16_t k; /* the next frame of the block, 0..504 */
};
bool adpcm_enc_frame(struct adpcm_enc *s, uint8_t *blk, int16_t l, int16_t r);
/* Up to n interleaved frames of `in` into blk, stopping at the block's end: the frames taken
 * (s->k == 0 after: the block is complete). The device's per-block path.
 */
int adpcm_enc_run(struct adpcm_enc *s, uint8_t *blk, const int16_t *in, int n);

#endif /* SP1LL_ADPCM_H_ */
