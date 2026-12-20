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

/* After sp1ll_render_begin, before the first step: the take is a re-record (an overdub pass
 * with no hand): the engine logs what it applies, its own outcomes and checkpoints, as a new jam
 * (its start state: sp1ll_render_ost once the take is in; its log: sp1ll_render_log, drained
 * whole after every step). 0, or < 0.
 */
int sp1ll_render_rerec(void);
uint32_t sp1ll_render_log(uint8_t *dst, uint32_t max);
const uint8_t *sp1ll_render_ost(void);

/* The clock at the start of the last step's block (before its events). */
struct sp1ll_clock {
	int64_t M, g0_q;  /* master frame, grid origin (Q32.32 frames, a beat point) */
	uint64_t beat_q;  /* beat, Q32.32 frames (0 = no tempo) */
	uint32_t at;      /* jam blocks since the take (an event's block) */
	uint8_t mode, bpb, playing, g0_k;
};
const struct sp1ll_clock *sp1ll_render_clock(void);

/* All of the render's state (a snapshot is a copy of these bytes; writing one back resumes). */
void *sp1ll_render_state(uint32_t *size);

/* checkpoints, bad, first bad block, snap mismatches, late events, underruns, blocks, jam id */
void sp1ll_render_stats(uint32_t s[8]);

/* Live (the studio's preview): the song at lba (blocks) as the device plays it, from 48 kHz
 * frame skip (whole stem blocks; the grid kept), tune: a tuning record (tune.h; NULL or bad: the
 * defaults). Then keys and faders (sp1ll_live_ev: type 1 key a v 1 down / 0 up, type 2 fader a
 * 0-3 v 0..1023), a new header for chains and macros (sp1ll_live_hdr: the slots reloaded), one
 * 2 ms block a step (reads served at once). Same calls = the same samples, on every build.
 */
int sp1ll_live_begin(uint32_t lba, uint32_t blocks, uint32_t skip, const uint8_t *tune, uint32_t tlen);
int sp1ll_live_ev(int type, int a, int v);
int sp1ll_live_hdr(const uint8_t *hdr);
int sp1ll_live_step(int16_t *out);
void sp1ll_live_stats(uint32_t s[18]);

/* The studio's bake (render.c): node types as the chain record's (1 filter .. 6 whammy). */
enum { SP1LL_BAKE_FILTER = 1, SP1LL_BAKE_COLOR, SP1LL_BAKE_GRAIN, SP1LL_BAKE_SPACE, SP1LL_BAKE_WAH,
       SP1LL_BAKE_WHAMMY };
#define SP1LL_BAKE_N 4096 /* frames per sp1ll_bake_run */
uint8_t *sp1ll_bake_par(void);     /* the node's 9 params (chain record order) */
int16_t *sp1ll_bake_buf(void);     /* SP1LL_BAKE_N interleaved stereo frames */
int sp1ll_bake_begin(int type, int hs); /* -1: not bakeable */
void sp1ll_bake_run(int n);

#endif
