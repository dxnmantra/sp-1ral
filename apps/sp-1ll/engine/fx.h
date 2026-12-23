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
	float noise;        /* knob: hiss that follows the sound's level (0: none) */
	float ng0, ng1;     /* its gain at block start / end */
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

/* ---- echo-verb: a diffused echo, mono in, on its own line ----
 * A feedback echo whose repeats pass three allpasses that live inside the echo's own line (one
 * shift register, no memory beside it): with smear at 0 the repeats are plain, toward its top
 * each repeat is smeared further, into a long tail. The line is 12 kHz mono mu-law at any
 * engine rate (the frames of a line sample are averaged in, the output is linear between line
 * samples): 512 ms in 6 KiB, a 6 kHz band, ~38 dB SNR; the loop's low-pass darkens every repeat.
 * n is a multiple of 4 (48 kHz) or 2 (24 kHz).
 */
#define FX_VERB_RATE 12000.0f
#define FX_VERB_LEN  6144
#define FX_VERB_AP   3

struct fx_verb {
	/* knobs: f1 decay (feedback 0.2 .. 0.92), f2 tone (the loop's low-pass 0.5 .. 5.3 kHz), f3
	 * smear (the allpasses' gain 0 .. 0.7), f4 time (60 .. 504 ms, log), vol mix
	 */
	float decay, tone, smear, time, mix;
	uint8_t line[FX_VERB_LEN];
	uint16_t w, d, dt;       /* the line's head; the echo's delay (cells) and its target */
	float fb, a, lpc, lp;    /* feedback, allpass gain, the loop's low-pass */
	float yl, yr;            /* the last line sample's output */
	float peak;              /* the tail's level after the block (the bus idles on it) */
	float e0, e1;            /* engage gain */
	bool wet_only;           /* on the send bus: the return, wet only */
};

void fx_verb_init(struct fx_verb *s);
void fx_verb_set(struct fx_verb *s, float engage);
void fx_verb_run(struct fx_verb *s, float *l, float *r, int n);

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

/* ---- granular: a cloud of up to 8 Hann grains over a 1 s mono window, with feedback ----
 * The window is 24 kHz mono at any engine rate (at 48 kHz a frame pair is averaged), stored as
 * 8-bit mu-law (G.711 companding) in the same 24 KiB the int16 window used to take: 24,576
 * samples, 1.02 s. The trade: ~38 dB SNR and a 12 kHz band, for 8x the memory and no extra
 * RAM. Grains always overlap (a new one every size / 4, jittered by spread), each a Hann
 * envelope over its life, reading at the pitch ratio with linear interpolation, panned by
 * spread (equal power), spawned around a read center that scans the window at speed.
 * Feedback: the grains' mono sum, through a resonant SVF (tone), goes back into the window with
 * the next block's input, soft-saturated before encoding, so the cloud keeps evolving after the
 * input stops. Feedback at its top is a freeze hold: the window takes no input, the cloud
 * loops over what it holds.
 * Every grain stays inside written audio for its whole life, so a freeze, a pause or a release
 * never makes a grain cross the write head: while the writer runs a grain may start close
 * behind it (the whole window to choose from), 10 ms of travel kept in reserve; once the
 * writer stops, a grain that would reach the head fades out early, inside that reserve.
 * Recapture writes one window length from the seam (the oldest sample), input only; the old
 * grains keep to the old part still ahead of the write (shortening to fit, down to 5 ms), then
 * the window freezes and the new grains fade in over 5 ms.
 * Texture (chain byte 45), extras on top of the knobs, 2 bits each, drawn per grain at its
 * spawn: bits 0-1 timing jitter of the spawn interval (+25, 50, 100 %), 2-3 pan spread (+0.25,
 * 0.5, 1 with a level down to -1.2, -2.5, -6 dB), 4-5 pitch scatter (+-0.3 st, +-3 st, octaves
 * -12 / 0 / +12), 6-7 reversed grains (1 in 4, 1 in 2, all). Texture 0 adds nothing.
 */
#define FX_GRAIN_WIN  12288 /* int16 values: 24 KiB, shared (engine.c's echo line) */
#define FX_GRAIN_LEN  24576 /* window samples: the same bytes as mu-law, 1.02 s at 24 kHz */

/* The window's 24 KiB is shared, one owner at a time (engine.c arbitrates, nothing is copied):
 *   granular   while it is latched: its window (the latch clears it, fx_grain_reset).
 *   the line   while the brake's wash runs: mu-law too, 24,576 samples (1.02 s) of the
 *              master mix, mono at 24 kHz, at half scale, written from the wash's start
 *              (unwritten samples read as silence: the line's fill count).
 * Granular cannot latch while the wash runs; a wash with granular engaged plays as crush.
 * The mu-law trade (test_fx test_mulaw, a 3-tone mix): SNR 37.7 dB at a full-scale mix, 36.2
 * at -20 dB, 28.6 at -40 (int16 at half scale: ~92 dB, but 512 ms of line in these bytes).
 */
extern const float fx_mu_dec[256];

/* x (int16 scale, within +-32768) to mu-law: sign, segment, 4 mantissa bits. */
static inline uint8_t fx_mu_enc(float x)
{
	int32_t s = (int32_t)x;
	uint32_t a = (uint32_t)(s < 0 ? -s : s);

	a = (a > 32635u ? 32635u : a) + 0x84u;
	uint32_t e = 24u - (uint32_t)__builtin_clz(a); /* a >= 0x84: bit 7..14 */

	return (uint8_t)((s < 0 ? 0x80u : 0u) | e << 4 | (a >> (e + 3u) & 15u));
}
#define FX_GRAIN_N    8
#define FX_GRAIN_BLK  48    /* window samples a 2 ms block */

struct fx_grain_v {
	uint32_t pos, inc; /* Q16.16 window samples, the step per engine frame */
	uint32_t left;     /* frames */
	float ep, dep;     /* envelope phase 0..64 */
	float gl, gr;      /* pan gains, 1 = centered */
	bool rev;          /* plays its span backward */
};

struct fx_grain {
	/* knobs: f1 speed (-2..+2, 192 = 1), f2 pitch (-24..+24 st), f3 size 10 ms..1 s, f4 spread
	 * (position spray up to the whole window, timing jitter +-50 %, pan; pitch scatter from 0.4
	 * up to +-0.6 st, octave-up shimmer from 0.8, up to 40 % of the grains),
	 * p2f1 feedback (0..0.95, >= 0.97 freeze hold), p2f2 tone (resonant low-pass below 128,
	 * high-pass above), vol mix (dry .. wet, equal power)
	 */
	float speed, pitch, size, spread, fb, tone, mix;
	float vs;   /* the voice speed (0.5 at half speed) */
	uint8_t tex;                   /* texture (above) */
	uint8_t ov;                    /* grains sounding at once, 1..8 (0: 4): a new one every size / ov */
	float keep;                    /* sound on sound, 0..1: what the window held a turn ago stays under
					* the input (0.975 a turn at 1, a little darker each turn)
					*/
	float prev, poct;              /* per grain: the chance it plays reversed; that it plays
					* another note (2 in 4 an octave down, 1 in 4 a fifth up,
					* 1 in 4 an octave up)
					*/
	bool frozen;
	bool hold;                     /* feedback at its top: no input written */
	bool wrote;                    /* the writer ran since the last run */
	uint8_t nfb;                   /* fbk samples waiting for the next write */
	int16_t buf[FX_GRAIN_WIN + 2]; /* as bytes: FX_GRAIN_LEN mu-law + sample 0 mirrored */
	uint32_t w;                    /* write head, window samples */
	uint32_t fill;                 /* recapture: samples left to write */
	float c;                       /* read center, window samples */
	struct fx_grain_v g[FX_GRAIN_N];
	uint32_t next, iv, len, inc;   /* spawn countdown, interval, size (frames), step (Q16) */
	uint32_t rng;
	float rate, norm, xg;          /* center scan, overlap gain, recapture fade-in */
	float fbg, fm[3];              /* feedback gain; the filter's output mix x, bp, lp */
	float a1, a2, a3, ic1, ic2;    /* the loop's SVF */
	float dcz;       /* the feedback's DC, taken out of it (grains in phase add up at DC: the window's loop
			  * passes 1 there first, and what builds is a level, not a sound)
			  */
	float fbk[FX_GRAIN_BLK];       /* the last block's feedback, written with the next input */
	float dry, wet;
	float kg, kin, kz;             /* keep: the old audio's gain, the input's, the low-pass on the old */
	float e0, e1;
	float *tap;                    /* NULL, or n frames: the grains alone as they went out, mono */
};

/* A clean state (init: + the rng seed). */
void fx_grain_init(struct fx_grain *g, uint32_t seed);
void fx_grain_reset(struct fx_grain *g);
void fx_grain_set(struct fx_grain *g, float engage);
/* n frames into the window (live with the feedback, or a recapture's fill, input only; the fill
 * ends exactly). Writes nothing at a freeze hold, outside a fill.
 */
void fx_grain_write(struct fx_grain *g, const float *l, const float *r, int n);
void fx_grain_run(struct fx_grain *g, float *l, float *r, int n);

/* ---- band bank ----
 * Resonant bands on the grains: FX_BANK_N two-pole band-pass resonators (2 state values each)
 * on notes of the song's scale, run at 24 kHz at either engine rate on the grains' mono sum
 * (fx_grain's tap), even bands left, odd right. Knobs 0..1: pitch (the whole bank -24..+24
 * semitones, in semitone steps), decay (the ring: 3 ms .. 2 s), tone (a tilt across the bands:
 * 0.5 level, below it the low bands, above it the high ones), wet (the grains .. the bands),
 * waves (each band's level moved by a sine, each band 0.3 of a turn after the one below; ph is
 * its phase in turns, the caller's to step or lock to the bar), noise (each band's level
 * wandering at random, smoothly) and nrate (new random levels 0.1 .. 20 times a second).
 * Coefficients and levels move once a block; the pole radius is capped below 1 and the states
 * flushed, the sum soft-clipped. in[] is the input, filled by the caller before run.
 */
#define FX_BANK_N    10
#define FX_BANK_RATE 24000.0f
#ifndef FX_BANK_FADE
#define FX_BANK_FADE 15 /* blocks (2 ms each) a band let go takes to fade out */
#endif

struct fx_bank {
	float pitch, decay, tone, wet, waves, noise, nrate;
	float ph;                 /* the waves' phase, turns */
	float base;               /* cents on every band: the song's tuning and play ratio */
	uint8_t root;             /* band 1's note (MIDI) */
	int8_t st[FX_BANK_N];     /* the bands: semitones above root */
	float y[FX_BANK_N][2];
	float c1[FX_BANK_N], lv[FX_BANK_N], nz[FX_BANK_N], nt[FX_BANK_N];
	float c2, np, w0, w1, ox[2];
	float kp, kd, kb;         /* what c1 / c2 were made from: semitones, decay, base */
	uint32_t rng;
	float peak;               /* |state| of the loudest band, for the tail's end */
	float gm;                 /* the most a band's level can be (the tail's end: fx_bank_quiet) */
	/* shed (fx_bank_shed): the bands at 12 kHz, and fewer of them driven */
	bool half;
	uint16_t drv;             /* the bands that are driven (bits); another fades out, then rests */
	uint8_t fd[FX_BANK_N];    /* a band's fade, blocks left: FX_BANK_FADE driven, 0 at rest */
	uint8_t live;             /* bands run in the last block */
	float c1h[FX_BANK_N], c2h; /* 12 kHz: the coefficients */
	float fh[FX_BANK_N];      /* ... a band's state there is its 24 kHz state over this (0: no such band at 12 kHz) */
	float oa[2];              /* the sums' last sample (12 kHz: lines between its samples) */
	float in[96];
};

void fx_bank_init(struct fx_bank *b);
/* The bands on a key: stacked thirds of its scale (major or minor) over 2.6 octaves from the
 * tonic between F#2 and F3; none: no key known, root, fourth and fifth of each of 3 octaves
 * from A2 (the pitch knob then walks them chromatically).
 */
void fx_bank_key(struct fx_bank *b, int tonic, bool minor, bool none);
void fx_bank_set(struct fx_bank *b, float engage);
void fx_bank_run(struct fx_bank *b, float *l, float *r, int n);
/* The bands have rung out: no band can put a quarter of a step of 16 bits into the sum. Then
 * true, and they are at rest (a bank that is not run meanwhile starts from silence).
 */
bool fx_bank_quiet(struct fx_bank *b);
/* The bands to rest at once (a bank that is not heard: its wet is down). */
void fx_bank_rest(struct fx_bank *b);
/* Less of it for less CPU, between two blocks: half = the bands run at 12 kHz (the same notes
 * and ring; a band over 5 kHz, a top pitch on a song sped up, is left out there); bands = how many
 * are driven, the quietest let go first. A band let go fades out in FX_BANK_FADE blocks and then
 * rests (not run); driven again it rings up from silence. Nothing steps.
 */
void fx_bank_shed(struct fx_bank *b, bool half, int bands);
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
