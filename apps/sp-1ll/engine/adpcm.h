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

#include <stdint.h>

#define ADPCM_BLOCK  512
#define ADPCM_FRAMES 505

/* One block -> 505 interleaved stereo frames (L, R). 0, or -1 for a bad step index. */
int adpcm_decode(const uint8_t *blk, int16_t *out);

/* 505 interleaved stereo frames -> one block. `idx` (2 entries, L then R) is the step
 * index the previous block of this stem ended on (0, 0 for the first block); updated to the
 * one this block ends on. Best of 5 start indices per channel (idx - 4 .. idx + 4, step 2,
 * least squared error; ties to the first).
 */
void adpcm_encode(const int16_t *in, uint8_t *blk, uint8_t idx[2]);

#endif /* SP1LL_ADPCM_H_ */
