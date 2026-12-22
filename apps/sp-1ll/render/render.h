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
void sp1ll_live_stats(uint32_t s[21]);

/* The studio's bake (render.c): node types as the chain record's (1 filter .. 6 whammy). */
enum { SP1LL_BAKE_FILTER = 1, SP1LL_BAKE_COLOR, SP1LL_BAKE_GRAIN, SP1LL_BAKE_SPACE, SP1LL_BAKE_WAH,
       SP1LL_BAKE_WHAMMY };
#define SP1LL_BAKE_N 4096 /* frames per sp1ll_bake_run */
uint8_t *sp1ll_bake_par(void);     /* the node's 9 params (chain record order) */
int16_t *sp1ll_bake_buf(void);     /* SP1LL_BAKE_N interleaved stereo frames */
int sp1ll_bake_begin(int type, int hs); /* -1: not bakeable */
void sp1ll_bake_run(int n);

/* The studio's wash (render.c; engine/wash.h): a group's stems through the wash levels, as the
 * bakes and as the player hears them. Par (SP1LL_WASH_PAR bytes): 0 levels (1 .. WASH_LEVELS),
 * 1 fader 2 (of 255: the bake it picks, wash_xf), 2 the song's key (tonic, 0x80 minor, 0x40
 * none), 3 unused (it was the low cut knob), 4 bit 0 "wash only" (a listener's switch: the dry group and the rest left out of the
 * mix), 8 + 16 k level k's record (wash.h), then three device records of 8 B: space at 136
 * (amount, decay, tone, smear, time, wet), color at 144 (amount, drive, wow, crush, tone), ring
 * at 152 (amount, pitch, decay, tone, wet, waves, noise, rate). A device at amount 0 is not run.
 * The cut curve on what the grains get (not on the dry share) at SP1LL_WASH_CUT: the count of
 * its points (2 .. SP1LL_WASH_CUT_PTS; fewer: no cut), the join (0 stepped, 1 linear,
 * 2 curved), then 3 B a point, by rising frequency: the frequency (u16 LE: 20 Hz x 1000 ^
 * (v / 65535)) and the cut (a byte: 48 dB x v / 255 down; 255 is the floor). The filter:
 * between two neighbors a shelf, half way between them (by octaves), as deep as they differ;
 * its steepness is the join: stepped as steep as one shelf goes (12 dB an octave at most),
 * linear the slope that spans the two points, curved 1.6 x that (flat at the points). Below
 * the first point and above the last the curve stays where they are. A first point on the
 * floor is not a shelf: below the second point everything is cut to nothing, 12 dB an octave
 * (two one-pole high-passes at the second point's frequency, 6 dB down there). One shelf can't
 * be steeper than 12 dB an octave nor place its ends exactly: the response is what
 * sp1ll_wash_cut's coefficients give, and that is the line the studio draws.
 * Each run: the group's sum (in) and the other stems' (rest) in, n frames at the engine's rate;
 * out: the mix the player hears (the dry group or the bakes by fader 2, the ring on them, the
 * rest, then color and space on all of it, then the device's master at the volume a start has:
 * its gain and soft limiter, sp1ll_wash_master(v) for one sample of a sum); bake k: level k
 * alone, what its track holds (no master on it).
 */
#define SP1LL_WASH_N   960
#define SP1LL_WASH_PAR 224
#define SP1LL_WASH_CUT 192 /* par: the cut curve */
#define SP1LL_WASH_CUT_PTS 6
#define SP1LL_WASH_CUT_F (4 + 5 * (SP1LL_WASH_CUT_PTS - 1)) /* floats sp1ll_wash_cut gives */
#define SP1LL_WASH_MK  160 /* par: the make-up's gains, a byte a washed stem and level (8 a stem; engine/wash.h WASH_MK_DB) */
#define SP1LL_WASH_STEMS 4 /* the player: a wash a washed stem (par 5: how many, 0 = 1; par 6: the muted ones, a bit each); sp1ll_wash_stem(s): stem s's share in, sp1ll_wash_in = stem 0's; bake k is stem 0's level k */
uint8_t *sp1ll_wash_par(void);
int16_t *sp1ll_wash_in(void);
int16_t *sp1ll_wash_stem(int s);
int16_t *sp1ll_wash_rest(void);
int16_t *sp1ll_wash_out(void);
int16_t *sp1ll_wash_bake(int k);
void sp1ll_wash_begin(int hs);
/* The cut curve's filter for the par as it is, at 48 kHz >> hs: the gain all through, the
 * high-pass's two numbers (a, b of y = a (x - x') + b y', twice; a = 0: none), the count of
 * shelves, then 5 a shelf (b0 b1 b2 a1 a2; y = b0 x + b1 x' + b2 x" - a1 y' - a2 y").
 */
const float *sp1ll_wash_cut(int hs);
/* For the tests: n (<= SP1LL_WASH_N) frames of sp1ll_wash_in through the cut alone, in place. */
void sp1ll_wash_cut_run(int n);
void sp1ll_wash_at(uint32_t blocks); /* after begin, the params set: the levels' scans as after that many blocks (96 >> hs frames each) */
void sp1ll_wash_run(int n);
int sp1ll_wash_master(int v); /* a sample of a sum through the player's last step */

#endif
