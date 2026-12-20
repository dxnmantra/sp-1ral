/*
 * sp-1ll chords: Nashville-number chord theory, voicing, the arpeggio pattern and the chord
 * sounds. Plain portable C like the rest of the engine (no Zephyr, no libm, deterministic
 * float). engine.c owns the gestures, the timing (snap, strum, arpeggio grid), the admission
 * and the source tap; this file turns its events into samples.
 *
 * Every tone change is an event at an output frame (ch_post): the render splits its block at
 * each one, so a strum's first tone lands on its grid point and the others follow at the
 * spacing, sample-exact.
 *
 * Sounds (song header chord type): pad (4 tones x 2 detuned PolyBLEP saws, shared SVF
 * low-pass, attack / release), pluck (Karplus-Strong, 4 strings), stem harmonizer (one mono
 * delay-line shifter, 3 tap pairs: the source stem's copies on chord tones) and stem
 * arpeggio (one tap pair stepped through the chord tones). Slice and the uploaded samples
 * are not built (they need a 24 KiB buffer that does not fit the static RAM gate).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_CHORD_H_
#define SP1LL_CHORD_H_

#include <stdbool.h>
#include <stdint.h>

#define CH_TONES 4
#define CH_LINE  2048 /* shifter line, mono float: 42.7 ms, 8 KiB (+ a guard sample) */
#define CH_STR   1024 /* pluck string, int16: down to 47 Hz */
#define CH_WIN   512  /* note-track window: one block of segments */
#define CH_WINS  2    /* window pairs: the source slot's 2 voices */
#define CH_EVQ   24

/* song header chord types */
enum { CH_PAD, CH_PLUCK, CH_SLICE, CH_HARM, CH_ARP, CH_SAMPLE, CH_STREAM, CH_TYPES };
/* events */
enum { CH_EV_ON = 1, CH_EV_OFF, CH_EV_DIP, CH_EV_TUNE };
/* arpeggio patterns (chord params byte 8 bits 0-1) */
enum { CH_UP, CH_DOWN, CH_UPDOWN, CH_RANDOM };

/* The chord buffer: one sound at a time. */
union ch_buf {
	struct {
		float line[CH_LINE + 1]; /* line[CH_LINE] mirrors line[0] */
		uint8_t win[CH_WINS][2][CH_WIN];
	} st;
	int16_t str[CH_TONES][CH_STR];
};

/* What the buttons chose: key (tonic 0-11, bit 7 minor), degree 1-7, color zone (0 triad,
 * 1 7th, 2 9th), vol- / vol+ held or latched, and the song's picks for them (vol-: 0 flip,
 * 1 dim, 2 power; vol+: 0 sus4, 1 sus2, 2 add9, 3 6th, 4 power).
 */
struct ch_q {
	uint8_t key, deg, zone;
	bool vdn, vup;
	uint8_t pdn, pup;
};

/* The chord's 4 tones (semitones above the tonic, ascending from the root; duplicates an
 * octave apart for a power chord), the 3 harmonizer tones (triad: root 3rd 5th; 7th: root
 * 3rd 7th; 9th: 3rd 7th 9th) and the root.
 */
void ch_tones(const struct ch_q *q, int8_t iv[4], int8_t hv[3], int8_t *root);
/* Close voicing as MIDI notes, ascending: led from prev (the nearest inversion, its mean
 * within a fifth of center), or around center when prev is NULL.
 */
void ch_voice(const int8_t iv[4], int tonic, int center, const uint8_t *prev, uint8_t out[4]);
/* Arpeggio step k (0 = the opening strum) over n = 4 x octaves notes: the note index
 * (tone = idx % 4, octave = idx / 4). dir < 0 plays the pattern reversed (random unchanged);
 * random draws from rng (one draw per call).
 */
int ch_arp_idx(int pat, int dir, uint32_t k, int n, uint32_t *rng);
/* A stem copy's shift (semitones) from the source's note nrel (semitones above the tonic,
 * fractional across songs) to chord tone tone: wrapped to -6..+5, 0 goes an octave down.
 * par: no note (the parallel fallback): the degree's root wrapped to -5..+6, + the tone.
 */
float ch_shift(int tone, int root, float nrel, bool par);

struct ch_tone {
	float note;    /* pad / pluck: MIDI note; stem: the chord tone above the tonic */
	int8_t oct;    /* stem arpeggio: the pattern's octave */
	uint8_t stage; /* 0 off, attack, sustain, release, dip */
	float e, rel;  /* envelope, its release per sample (log2) */
	uint32_t dip;  /* dip: frames to the bottom */
	float p[2];    /* pad saw phases */
	float d, g, x1; /* pluck delay (frames), loop gain, the averager's input */
	uint32_t exc, nz, w; /* pluck excitation frames left, its noise, the string's write index */
	float st, tgt, slew; /* stem shift: sounding, target, step per block */
	uint32_t ph;   /* stem tap pair phase (Q32: one window) */
	int32_t dph;   /* its step per frame */
	float rot[2];  /* cos / sin of the step's angle */
};

struct ch_ev {
	uint64_t at; /* output frame */
	uint8_t kind, tone;
	int8_t oct;
	float v;     /* ON / TUNE: note or tone; DIP: frames to the bottom */
};

/* The chord filter (the engine's fader 3, set setting): a resonant low-pass over the chord,
 * in the pad's own low-pass state (the pad's filter takes the lower cutoff and the damping;
 * the other sounds run it over their sum). The cutoff is CH_F_LO Hz x 2^(fc / 65535 x
 * CH_F_OCT): 70 Hz .. 17.9 kHz.
 */
#define CH_F_LO  70.0f
#define CH_F_OCT 8.0f

struct chord {
	uint8_t type;
	uint8_t damp;  /* the chord filter: 128 / Q, 0 = off (the pad's own low-pass alone) */
	uint16_t fc;   /* its cutoff, log (above) */
	float level, att, rel, cut, det; /* from the song's params */
	struct ch_tone t[CH_TONES];
	struct ch_ev ev[CH_EVQ];
	uint8_t nev;
	float base;   /* cents: the sounding key against A440 (tuning + play ratio) */
	float bend;   /* semitones */
	float nrel;   /* stem: the source note above the tonic */
	bool par;     /* stem: no note, parallel intervals */
	int8_t root;  /* stem: the struck degree's root above the tonic */
	uint32_t w;   /* shifter line write index */
	float ic1, ic2; /* pad low-pass */
	uint32_t rng; /* pluck excitation */
};

void ch_init(struct chord *c, uint32_t seed);
/* A sound from the song's chord field (type, params[15]): its params, a clean state, the
 * buffer cleared.
 */
void ch_load(struct chord *c, union ch_buf *b, int type, const uint8_t *prm);
/* Queue an event (sorted by frame; equal frames keep their order). false = the queue is full. */
bool ch_post(struct chord *c, uint64_t at, int kind, int tone, float v, int oct);
/* Drop queued events of a kind (0 = all) at or after frame at. */
void ch_cancel(struct chord *c, int kind, uint64_t at);
/* One block of ENG_BLOCK frames starting at output frame t0: src = the stem source (mono,
 * harmonizer / arpeggio), y = the chord, mono (overwritten; may be src), before its level
 * (c->level).
 */
void ch_render(struct chord *c, union ch_buf *b, const float *src, float *y, uint64_t t0);
bool ch_silent(const struct chord *c); /* every tone off, nothing queued */

#endif /* SP1LL_CHORD_H_ */
