/*
 * sp-1ll effects: the DSP blocks, plain portable C like the rest of the engine (no Zephyr, no
 * libm: own exp2 / log2 / tan / sin, deterministic float with the same op order everywhere).
 * Audio is float stereo blocks in the engine's int16 scale (+-32768). Each effect has its
 * params as knobs 0..1 (the chain record's u8 / 255); fx_*_set() turns them into coefficients
 * once per block, fx_*_run() processes n frames in place. Nothing here knows slots or targets:
 * engine.c owns the instances, their targets, the engage fades and the admission.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_FX_H_
#define SP1LL_FX_H_

#include <stdbool.h>
#include <stdint.h>

#define FX_RATE 48000.0f

/* ---- math ---- */
float fx_exp2(float x);
float fx_log2(float x); /* x > 0 */
float fx_tan(float x);  /* 0 <= x < pi / 2 */
float fx_sin1(float p); /* sin(2 pi p) */
float fx_pow(float x, float y); /* x >= 0 */
uint32_t fx_rng(uint32_t *s);   /* xorshift32 */

/* ---- filter: one TPT state-variable filter, its mode is the output mix ---- */
enum { FX_LPHP, FX_SCOOP, FX_MIDS };

struct fx_filter {
	/* knobs: f1 cutoff (lp/hp: resting DJ value, 0.5 = off) / center, f2 resonance / depth /
	 * width, f3 LFO depth, f4 LFO rate, p2f1 mode (0, 1, 2), p2f2 scoop width, vol mix
	 */
	float f1, f2, lfo_d, lfo_r, sw, mix;
	uint8_t mode;
	float dj;    /* the slot's DJ value, -1..1, 0 = off (center) */
	float ic1[2], ic2[2];
	float a1, a2, g, k;
	float c[3], c0[3]; /* output mix x, lp, bp: this block's target, the last block's */
	uint8_t pmode, xf;  /* the mode last block; blocks left of a mode change's glide */
};

void fx_filter_init(struct fx_filter *f);
/* Coefficients for the next block: lfo = LFO phase 0..1, engage = the instance's gain 0..1. */
void fx_filter_set(struct fx_filter *f, float lfo, float engage);
bool fx_filter_quiet(const struct fx_filter *f); /* off: DJ at center, LFO idle */
void fx_filter_run(struct fx_filter *f, float *l, float *r, int n);

/* ---- tape color: wow / flutter delay, asymmetric soft clip, bitcrush, tone ---- */
#define FX_COLOR_LINE 256

struct fx_color {
	float drive, wow, crush, tone, mix; /* knobs */
	float line[FX_COLOR_LINE][2]; /* L / R interleaved: one address per frame */
	uint32_t w, rng;
	float pw, pf;       /* wow / flutter phase 0..1 */
	float d0, d1;       /* delay (frames) at block start / end */
	float nz, nzt;      /* smoothed noise */
	float g, mk, bias0, slope; /* clip */
	float q, hold_n;   /* crush: levels, S&H length */
	float hl[2], hc;   /* S&H value, counter */
	float tc, ts[2];   /* tone */
	float dc[2], dcx[2];
	float e0, e1;      /* engage gain at block start / end */
};

void fx_color_init(struct fx_color *c, uint32_t seed);
void fx_color_set(struct fx_color *c, float engage);
void fx_color_run(struct fx_color *c, float *l, float *r, int n);

/* ---- spring reverb: 2 dispersive springs, mono in, L / R = spring A / B, + kick ---- */
#define FX_SPRING_AP 6

struct fx_spring {
	float decay, tone, disp, drip, mix; /* knobs */
	int16_t la[1856], lb[2144];          /* 37 / 43 ms + modulation room */
	uint32_t wa, wb;
	float apa[FX_SPRING_AP][3], apb[FX_SPRING_AP][4]; /* stretched allpasses, K = 3 / 4 */
	uint32_t ka, kb;
	float a;                 /* allpass coefficient */
	float ga, gb, g_boost;   /* feedback */
	float lpa, lpb, lpc;     /* loop low-pass */
	float hp, hpx, hpc;      /* input pre-emphasis */
	float ph, dr, drt;       /* delay LFO phase, drip offset + target */
	uint32_t drng, krng, drip_left;
	uint32_t crash_left, burst_left;
	float burst_amp;
	bool burst_clip;
	float peak;              /* |L| + |R| of the block's last frame (the bus idles on it) */
	float e0, e1;            /* engage gain */
	bool wet_only;           /* on the send bus: the return, wet only */
};

void fx_spring_init(struct fx_spring *s, uint32_t seed_drip, uint32_t seed_kick);
void fx_spring_set(struct fx_spring *s, float engage);
void fx_spring_run(struct fx_spring *s, float *l, float *r, int n);
void fx_spring_knock(struct fx_spring *s); /* 5 ms HP noise burst, +12 dB */
void fx_spring_crash(struct fx_spring *s); /* 20 ms burst, +20 dB, clipped; feedback 0.98 300 ms */

/* ---- auto-wah: follower (or synced LFO) -> exp cutoff 300 Hz - 3 kHz -> SVF lp + bp ---- */
struct fx_wah {
	float sens, range, q, mode, mix; /* knobs */
	float env, att, rel;
	float sum;                       /* |x| summed over the follower's current step */
	float ic1[2], ic2[2], a1, a2, g, k;
	float e0, e1;
};

void fx_wah_init(struct fx_wah *w);
/* lfo: phase 0..1 of the synced LFO (used when mode is LFO) */
void fx_wah_set(struct fx_wah *w, float lfo, float engage);
void fx_wah_run(struct fx_wah *w, float *l, float *r, int n);

/* ---- sidechain duck: a follower on the key (mono, pre-fader) or a beat pump ---- */
struct fx_duck {
	float depth, rel, key, mode; /* knobs */
	float env, att, relc, g;
	float e0, e1;
};

void fx_duck_init(struct fx_duck *d);
void fx_duck_set(struct fx_duck *d, float engage);
/* key: n mono frames of the key slot (NULL in pump mode); beat0 / beat1: beat phase at the
 * block start / end (pump mode).
 */
void fx_duck_run(struct fx_duck *d, const float *key, float beat0, float beat1, float *l,
		 float *r, int n);

/* ---- split: clean / dirty paths, optional LR2 / LR4 crossover, clean-path alignment ----
 * out = LP(x) + (1 - b) HP(x) + b chain(HP(x)), or (1 - b) x + b chain(x) with the crossover
 * off. LR2: one SVF at Q 0.5, highs = -HP, so LP + highs = a 1st-order allpass. LR4: two
 * Butterworth SVFs for LP4, highs = AP2 - LP4 (AP2 = the first SVF's allpass), so LP4 + highs
 * = AP2. Both flat. The clean path is delayed by d frames (< FX_ALIGN), the dirty nodes' fixed
 * latency: the last block's clean path is kept for it. Blocks are FX_ALIGN frames.
 */
#define FX_ALIGN 96 /* 2 ms */
enum { FX_XO_OFF, FX_XO_LR2, FX_XO_LR4 };

struct fx_split {
	uint8_t xo;
	float a1, a2, g, k;       /* the crossover SVF at fc */
	float s[2][4];            /* per channel: SVF 1 (ic1, ic2), SVF 2 (ic1, ic2) */
	float line[2][FX_ALIGN];  /* the last block's clean path */
	uint8_t d, d0;            /* alignment (frames): this block, the last one */
};

void fx_split_init(struct fx_split *s);
/* Crossover mode and its frequency (hz): at a chain load (resets the crossover states). */
void fx_split_set(struct fx_split *s, int xo, float hz);
/* The chain record's crossover byte: 40 Hz .. 2 kHz, log, 256 steps. */
float fx_split_hz(uint8_t v);
/* l, r (the signal at the split) -> the dirty path's input (the highs, or all of it) in
 * place; cl, cr = the clean path (lows + (1 - b) highs; with the crossover off, x, weighted in
 * the post), b gliding b0 -> b1 over the n frames.
 * cl and cr need FX_ALIGN frames of room before them (the alignment taps).
 */
void fx_split_pre(struct fx_split *s, float *l, float *r, float *cl, float *cr, float b0,
		  float b1, int n);
/* l, r = the dirty path's output -> the aligned clean path + b dirty, in place. */
void fx_split_post(struct fx_split *s, float *l, float *r, const float *cl, const float *cr,
		   float b0, float b1, int n);

#endif /* SP1LL_FX_H_ */
