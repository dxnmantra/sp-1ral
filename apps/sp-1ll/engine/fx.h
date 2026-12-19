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
/* The engine's rate shift this block: 0 = 48 kHz, 1 = 24 kHz (a lo-fi mix, engine.c eng_hs).
 * The engine sets it before a block's effects; every fx_*_set / fx_*_run derives its times and
 * coefficients from FX_FS, so an effect sounds the same at either rate.
 */
extern uint8_t fx_hs;
#define FX_FS (FX_RATE / (float)(1 << fx_hs))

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

/* ---- whammy / harmonizer: a delay-line pitch shifter ----
 * Two taps 180 deg apart sweep a 30 ms window, Hann crossfaded (the gains sum to 1), Hermite
 * reads of an int16 stereo line. The second interval is a second tap pair on the same line.
 */
#define FX_SHIFT_LINE 1536 /* frames: 32 ms, 6 KiB; + 3 mirrored for the Hermite reads */

struct fx_shift_pair {
	float ph;   /* window phase 0..1 at the block start */
	float r;    /* pitch ratio this block */
};

struct fx_shift {
	/* knobs: f1 interval / bend (-24..+24 st, 128 = 0), f2 glide (0..1 s), f3 2nd interval
	 * (off, +3, +4, +5, +7, +12, -12), f4 harmonizer mix (0 = shifted only .. 1 = dry +
	 * copies)
	 */
	float bend, glide, iv2, mix;
	int16_t line[FX_SHIFT_LINE + 3][2];
	uint32_t w;
	float st;   /* the gliding interval, semitones */
	bool two;   /* the 2nd interval runs */
	struct fx_shift_pair p[2];
	float dry, wet;
	float e0, e1;
};

void fx_shift_init(struct fx_shift *s);
void fx_shift_set(struct fx_shift *s, float engage);
void fx_shift_run(struct fx_shift *s, float *l, float *r, int n);
/* The knob as semitones: -24..+24, an integer when within 0.1 of one. */
float fx_shift_st(float k);
/* f3's zone as semitones, 0 = off. */
int fx_shift_iv2(float k);

/* ---- granular: 4 grains over a 24 KiB window ----
 * The window is int16, 128 ms stereo or 256 ms mono (the sum). Grains read at the pitch ratio
 * over the voice speed, linear interpolation, an envelope morphed from 3 tables by warp; they
 * spawn around a read center that scans the window at speed x stretch. Every grain stays
 * inside written audio for its whole life, assuming the writer may stop or run at any time,
 * so a freeze, a pause or a release never makes a grain cross the write head.
 * Recapture writes one window length from the seam (the oldest frame); the old grains keep to
 * the old part still ahead of the write (shortening to fit, down to 5 ms), then the window
 * freezes and the new grains fade in over 5 ms.
 * Texture (chain byte 45), 2 bits each, drawn per grain at its spawn and kept for its life:
 * bits 0-1 timing jitter of the spawn interval (off, +-25, 50, 100 %), 2-3 spread (pan +-0.25,
 * 0.5, 1 with a level down to -1.2, -2.5, -6 dB; L + R = 2 x level), 4-5 pitch scatter
 * (+-0.3 st, +-3 st, octaves -12 / 0 / +12), 6-7 reversed grains (1 in 4, 1 in 2, all).
 * Texture 0 draws nothing extra: the same samples as without it.
 */
#define FX_GRAIN_WIN  12288 /* int16 values: 24 KiB */
#define FX_GRAIN_N    4
#define FX_GRAIN_ENV  64

struct fx_grain_v {
	uint32_t pos, inc; /* Q16.16 window frames */
	uint32_t left;     /* frames */
	float ep, dep;     /* envelope phase 0..64 */
	float gl, gr;      /* the grain's gains (spread), 1 = centered */
	bool rev;          /* plays its span backward */
};

struct fx_grain {
	/* knobs: f1 speed (-2..+2, 192 = 1), f2 pitch (-24..+24 st), f3 size 5..80 ms, f4
	 * spray 0..48 ms, p2f1 warp, p2f2 stretch (-1..+2, 170 = 1), vol density 1..4
	 */
	float speed, pitch, size, spray, warp, stretch, dens;
	float vs;   /* the voice speed (0.5 at half speed) */
	bool mono;
	uint8_t tex;                   /* texture (above) */
	int16_t buf[FX_GRAIN_WIN + 2]; /* + one mirrored frame */
	uint32_t n, w;                 /* window frames, write head */
	uint32_t fill;                 /* recapture: frames left to write */
	bool frozen;
	float c;                       /* read center, window frames */
	struct fx_grain_v g[FX_GRAIN_N];
	uint32_t next, iv, len, inc;   /* spawn countdown, interval, size, read step (Q16) */
	uint32_t spray_f, rng;
	float rate, norm, xg;          /* center scan, density gain, recapture fade-in */
	float tab[3][FX_GRAIN_ENV + 2]; /* percussive, Hann, swell */
	float mt[FX_GRAIN_ENV + 2];     /* the morph off Hann */
	float mw;                       /* warp of mt, -1 = none yet */
	const float *env;
	float e0, e1;
};

/* Tables (once, at boot) and a clean state; reset: a clean state, the tables kept. */
void fx_grain_init(struct fx_grain *g, uint32_t seed);
void fx_grain_reset(struct fx_grain *g, bool mono);
bool fx_grain_hann(float warp); /* the warp knob at Hann (no morph) */
void fx_grain_set(struct fx_grain *g, float engage);
/* n frames into the window (live, or a recapture's fill; the fill ends exactly). */
void fx_grain_write(struct fx_grain *g, const float *l, const float *r, int n);
void fx_grain_run(struct fx_grain *g, float *l, float *r, int n);
void fx_grain_recap(struct fx_grain *g);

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
	uint8_t hs;               /* fx_hs the coefficients are for */
	float hz;                 /* the crossover frequency */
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
