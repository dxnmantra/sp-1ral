/*
 * sp-1ll jam renderer (render.c). SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_RENDER_H_
#define SP1LL_RENDER_H_

#include <stdint.h>

/* Supplied by the caller: n 512 B blocks of the card from lba into dst; 0 or nonzero. */
int sp1ll_card_read(uint32_t lba, uint32_t n, uint8_t *dst);

/* Take the jam whose block 0 is at lba (len blocks): 0, or < 0 (not a jam). */
int sp1ll_render_begin(uint32_t lba, uint32_t len);

/* One 2 ms block (96 stereo frames) into out: 0 = more, 1 = done (the replay ended, 100 ms
 * of its tail rendered), < 0 = error.
 */
int sp1ll_render_step(int16_t *out);

/* The ADPCM block the last step completed, or NULL: the replay's output (its blocks only, the
 * last one padded with silence) through the device's master record encoder, for a byte
 * comparison with the jam's recording.
 */
const uint8_t *sp1ll_render_adpcm(void);

/* checkpoints, bad, first bad block, snap mismatches, late events, underruns, blocks, jam id */
void sp1ll_render_stats(uint32_t s[8]);

#endif
