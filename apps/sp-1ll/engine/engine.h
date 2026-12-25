/*
 * sp-1ll engine core: plain portable C (no Zephyr, no libm in the audio path), so the same
 * sources run on the SP-1, on native_sim, in the host tests and later in the studio render.
 *
 * Everything outside reaches the engine through a small port:
 *   input  eng_post_input() (control thread: raw keys, 10-bit faders) and eng_post_io()
 *          (eMMC owner: read done, measured rate): two lock-free single-producer queues,
 *          applied at the next audio block start and stamped with that block's index;
 *   time   the block index (96 frames = 2 ms at 48 kHz); the engine reads no clock;
 *   audio  eng_render() fills one block of interleaved int16 stereo;
 *   reads  port.read(lba, n, dst): one request in flight, answered by an ENG_EV_READ;
 *   state  port.playing() (the exit gate), port.poweroff(), eng.led[] (8 LEDs).
 * Same events in = the same samples out (host test: bit-identical).
 *
 * Songs: up to 8 voices (2 per slot during a crossfade or a parked mix) play stems of up to
 * 8 songs at once, each song on its own timeline, tempo-matched to one master beat clock.
 * The set list (eng_set_list) is a list of items: song extents (with a role swap), scenes
 * (a block of the set record) and separators; the engine reads a cued song's header, or a
 * cued scene and its songs' headers, itself, through the same read port.
 *
 * Lanes: 4 modulation lanes from the set record (eng_lanes_set), stepped at each block start
 * like the macros, bar-locked to the master clock, admitted against the same budget; the draw
 * context (Function tap, then held) edits them on the device (eng_draws_pack / _load: the
 * app's store bytes).
 *
 * Effects (fx.h has the DSP): one instance each (a filter per slot + one more), latched on a
 * slot, the master or (the echo-verb) the send bus, admitted against the cycle budget of the voices
 * playing (eng_fx_budget). Each slot plays its stem's chain (the song header's chain record,
 * or the default): nodes in their order, a split into a clean path (aligned to the dirty
 * nodes' fixed latency, optional LR2 / LR4 crossover: only the highs go dirty) and a dirty one,
 * summed by the blend. A switch loads the new stem's chain: its on-at-start nodes are
 * admitted in chain order and a refused one stays bypassed (nack, ENG_EV_REFUSE); a load
 * never moves an instance. A slot with an effect, a split or a send renders apart, runs its
 * chain then the instances it holds outside the chain in the fixed order, and adds its
 * post-fader send; a slot without renders straight into the mix as before, so the dry path
 * is bit-identical. Function + a fader plays the slot's flavor macro (the song's macro
 * record, or its role's default). Chance rolls (one seeded xorshift32 per action, rolled on
 * its grid while its effect is engaged) fire beat repeat
 * retriggers / stutters and granular recaptures / freezes. Track n held + rwd freezes slot n's
 * granular (or recaptures it once frozen, at the drop; moving the instance there if needed),
 * + fwd releases it at the drop; slot n's window writer pauses while the slot is cut.
 * ENG_EV_CPU (the app's guard: 8 blocks over 90 % on average, eng_guard_step) fades the newest
 * effect out; the macro that engaged it leaves it alone until it is back at the bottom; with no
 * effect or chord to fade it lands the brake at once, else releases the
 * live slot. The brake works on the master bus in one of three sounds (tape / crush / wash,
 * eng_cfg.brake; engine.c tape_on) and is admitted like a latch at its style's cost
 * (ENG_CY_BTAPE + style): over the budget it is refused with a nack.
 *
 * Chords (chord.h has the theory and the sounds): Function + Track n strikes degree n of the
 * lead's key (pairs 1+2 / 3+4 / 2+3 = 5 / 6 / 7, re-voiced within 30 ms; the set's chord
 * layout `wide`: Tracks 1-4 = degrees 1, 4, 5, 6, the pairs 2 / 3 / 7), snapped, and arms
 * the chord keys until Function is released: rocker tap = strum the whole chord (fwd up, rwd
 * down, the first tone on the grid point, then the song's spacing); the strikes of one
 * Function hold are a phrase (the first 8), and each rocker press strums its next chord, from
 * the first again after a strike and around at the end; rocker hold = the chord
 * sustains (rocker hold `chords`) or arpeggiates on the arp grid from step 2 (`arpeggiator`),
 * vol- / vol+ = the song's quality picks (tap latches, hold momentary), fader 4 = color
 * (triad / 7th / 9th), fader 3 = bend or the chord filter (the set's). The chord sound is the lead song's, admitted at a
 * strike like a latch. The stem sounds (harmonizer, arpeggio) tap the chord source slot's
 * voices before its gain and read the song's note track, two 512-segment windows per voice
 * in the chord buffer, loaded through the read port at header priority.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_ENGINE_H_
#define SP1LL_ENGINE_H_

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "adpcm.h"
#include "chord.h"
#include "fx.h"
#include "live.h"

#define ENG_RATE     48000
#define ENG_BLOCK    96            /* frames per audio block: 2 ms */
#define ENG_SLOTS    4
#define ENG_VOICES   8             /* voices 1-4 have the long rings */
#define ENG_MVOL_STEPS 16          /* the master volume's steps (the mix's gain: the step's share, squared) */
#define ENG_MVOL_DEF   12          /* ... and the one a start has */
#define ENG_SONGS    16            /* songs referenced: voices, the cue, previous sources */
#define ENG_FPB      ADPCM_FRAMES  /* frames per 512 B song block */
#define ENG_CACHE    28            /* blocks per voice 1-4: ring 24 + jump 4 */
#define ENG_CACHE_B  20            /* voices 5-8: ring 16 + jump 4 */
#define ENG_READ_MAX 8             /* blocks per read (one CMD18) */
#define ENG_QLEN     64
#define ENG_PEND     16            /* snap queue */
#define ENG_UP_K     4             /* the upsampler's half-band taps a side (24 -> 48 kHz) */
#define ENG_DN_K     8             /* the chord decimator's (48 -> 24 kHz) */
#define ENG_MS(ms)   ((uint32_t)(ms) / 2u) /* ms -> blocks */

/* Key routing (set byte 95) for a unit whose vol+ or vol- key is broken: the dead key is ignored
 * and the live one does both (engine.c route_key): a tap (< 250 ms) is its own action at the
 * release, a hold is the dead key's from 250 ms (in draw with vol+ out, the other way round:
 * taps are tap tempo, timed by their releases, a hold the morph). The restart is Track 2 + Track 3 + the live key held
 * 2 s (main.c tells the kit). Stock: both keys as they are.
 */
enum { ENG_VR_STOCK, ENG_VR_NO_UP, ENG_VR_NO_DN };

enum eng_key { ENG_T1, ENG_T2, ENG_T3, ENG_T4, ENG_PLAY, ENG_RWD, ENG_FWD, ENG_VDN, ENG_VUP,
	       ENG_FN, ENG_KEYS };

enum eng_ev_type {
	ENG_EV_KEY = 1, /* a = enum eng_key, v = 1 down / 0 up */
	ENG_EV_FADER,   /* a = fader 0-3, v = 0..1023 */
	ENG_EV_READ,    /* v = 1 ok / 0 failed: the request in flight is done */
	ENG_EV_RATE,    /* v = measured read rate, blocks/s (admission capacity) */
	ENG_EV_CPU,     /* a block took over 90 % of its time: the newest effect fades out */
	ENG_EV_REFUSE,  /* an outcome, never posted (port.trace only): a chain load left a node
			 * bypassed, a = slot, v = node 0-3 (4 = the split); also counted */
	ENG_EV_USB,     /* v = 1 a USB host opened the audio stream (alternate 1), 0 closed it
			 * (alternate 0, reset, suspend, unplug); post with eng_post_io */
};

/* Chord settings of the set (the start state): the chord source and the rocker hold. */
enum { ENG_SRC_SONG, ENG_SRC_TRACK, ENG_SRC_TOUCH };
/* Function + Track pad modes (set byte 164), exactly one: chords; hot cues (the lead song jumps
 * to cue n on the next beat; pairs 1+2 / 3+4 / 2+3 = cues 5 / 6 / 7); loop-roll pads (a
 * momentary 1/4, 1/8, 1/16, 1/32 roll while held, slip: the song goes on where it would have
 * been); punch pads (slot n's flavor macro at its stored depth while held, or out to the bottom
 * when it is up; value 4 was the fx throws of 0.20.0). The home rocker
 * tap (byte 165): nothing, or cue next / previous item (with the Play loop on: its length). The armed rocker tap (byte 166):
 * strum, voicing walk (inversion up / down), octave up / down.
 */
enum { ENG_PAD_CHORDS, ENG_PAD_HCUE, ENG_PAD_ROLL, ENG_PAD_STAB, ENG_PAD_PUNCH, ENG_PAD_PITCH,
       ENG_PAD_GRAIN }; /* granular on the master mix (struct eng gr) */
/* The granular mode's faders under Function, 1 to 4. */
enum { ENG_GR_HEAD, ENG_GR_MACRO, ENG_GR_SIZE, ENG_GR_PITCH }; /* the default map's faders */
/* the band bank's values (fx.h), of 255. WRATE: below 128 free, 0.05 .. 10 Hz; from 128 a turn
 * every 16, 8, 4, 2, 1, 1/2, 1/4, 1/8 beats (16 values each), locked to the bar
 */
enum { ENG_BK_PITCH, ENG_BK_DECAY, ENG_BK_TONE, ENG_BK_WET, ENG_BK_WAVES, ENG_BK_WRATE,
       ENG_BK_NOISE, ENG_BK_NRATE, ENG_BK_N };
/* What a granular macro or action moves (a target's param), each a value of 255: the grains
 * (the playhead, the mix dry .. grains: off its bottom it latches granular on the master, size,
 * pitch, spread, feedback, tone), the band bank (ENG_GP_BANK + ENG_BK_*), tape color on the
 * master after the grains (drive, wow, crush, tone: on while drive, wow or crush is above 0)
 * and the echo-verb on the master (mix, decay, tone, smear, time: on while its mix is above 0);
 * then the cloud: scan (the read point's speed against the song's: 255 = 1x, it stays where
 * the playhead put it, a fixed way behind the newest audio; below, it falls behind, so the
 * grains stretch the audio out, down to 0 = it stands still; at the window's oldest audio it
 * turns around and comes back, and turns again at the playhead), reverse (the chance a grain plays backward, 255 = all),
 * intervals (the chance a grain plays another note: of those 2 in 4 an octave down, 1 in 4 a
 * fifth up, 1 in 4 an octave up) and drift (the read point wanders, smoothly and at random, up
 * to a quarter of the window either way at 255) and density (the grains sounding at once, 1 at 0
 * to all 8 at 255, a new one every size / that many; 109: the 4 of a set without it) and keep
 * (sound on sound: how much of what the window held a turn, 1.02 s, ago stays under the input,
 * a little darker each turn; 0 none, 255: 0.975 of it, the input down to 0.22).
 */
enum { ENG_GP_HEAD, ENG_GP_MIX, ENG_GP_SIZE, ENG_GP_PITCH, ENG_GP_SPREAD, ENG_GP_FEEDBACK,
       ENG_GP_TONE, ENG_GP_BANK, ENG_GP_COLOR = ENG_GP_BANK + ENG_BK_N, ENG_GP_VERB = ENG_GP_COLOR + 4,
       ENG_GP_SCAN = ENG_GP_VERB + 5, ENG_GP_REV, ENG_GP_OCT, ENG_GP_DRIFT, ENG_GP_DENS, ENG_GP_KEEP, ENG_GP_N };
/* The granular mode's map (set bytes 192-478): 7 records of ENG_GM_REC bytes, faders 1-4 then
 * Track 1-3. A record: flags (bit 0 set: this record, else the default one; bit 1 a fader:
 * bipolar, from at the fader's center, to at its top, mirrored below; an action: latched, a
 * press toggles it), then ENG_GM_T targets of 4 B in the flavor macros' v2 layout: param
 * (ENG_GP_*; ENG_GP_N and up: no target), zone index << 4 | curve, from, to. A fader's target
 * moves from .. to over its zone of the travel; an action's jumps to its to while held.
 */
#define ENG_GM_T   10
#define ENG_GM_REC (1 + 4 * ENG_GM_T)
#define ENG_GM_N   7
enum { ENG_RT_CUE, ENG_RT_LEN }; /* (LEN: nothing with no loop on) */
enum { ENG_RA_STRUM, ENG_RA_INV, ENG_RA_OCT };
enum { ENG_HOLD_CHORDS, ENG_HOLD_ARP, ENG_HOLD_RATCHET };
/* Fader 3 after a strike (set byte 171): bend, or the chord filter (a resonant low-pass on the
 * chord alone, top = open; chord.h). A sound other than the pad pays ENG_CHF_CY for it (the
 * pad's own low-pass does the work); an estimate, to be measured on hardware.
 */
enum { ENG_F3_BEND, ENG_F3_FILTER };
#define ENG_CHF_CY 25

/* Effect instances: the filter one per slot (that slot's chain filter node, which its DJ
 * value drives) + one for the master, tape color and the whammy shifter pools of 2, the rest
 * one each. Chain node
 * types (song header chain record): 0 empty, 1 filter, 2 color, 3 granular, 4 space (the echo-verb),
 * 5 auto-wah, 6 whammy.
 */
enum eng_fx_id { ENG_FX_F1, ENG_FX_F2, ENG_FX_F3, ENG_FX_F4, ENG_FX_FM, ENG_FX_COLOR,
		 ENG_FX_COLOR2, ENG_FX_VERB, ENG_FX_WAH, ENG_FX_DUCK, ENG_FX_BREP, ENG_FX_SHIFT,
		 ENG_FX_SHIFT2, ENG_FX_GRAIN, ENG_FX_N };
enum { ENG_TGT_MASTER = 4, ENG_TGT_SEND = 5 }; /* targets: slots 0-3, master, send bus */
/* Chance actions; recapture and freeze are granular's (freeze toggles). */
enum eng_fx_act { ENG_ACT_0, ENG_ACT_1 /* retired with the spring: never fire */, ENG_ACT_RETRIG, ENG_ACT_STUTTER, ENG_ACT_RECAP,
		  ENG_ACT_FREEZE, ENG_ACTS };
#define ENG_KNOBS 9 /* p1-p4, page 2 p5-p8, vol */
#define ENG_MT    6 /* a flavor macro's targets (a v2 record; v1 has 4) */

/* Admission costs, cycles per 48 kHz frame (1,333 at 64 MHz; the cap is budget_pct of it):
 * measured on the M4 instruction model; re-baseline from the device cycle bench. These are
 * the defaults: the app's tuning record (tune.h) sets eng_cfg.cost, and every admission reads
 * that one table. A voice costs VOICE at 1.0x or RESAMPLE, + XFADE - VOICE while it
 * crossfades (a queued switch is admitted when it fires), CUT on a cut slot (not rendered once silent).
 * A shifter costs SHIFT, + SHIFT2 with its 2nd interval; granular GRAIN, +
 * GSRC capturing from another source than its own input (WARP, GSPR: unused since 0.17.0). The chord sound costs PAD, PLUCK,
 * HARM (3 copies) or SARP (the stem arpeggio) while it sounds; a stem sound's source slot
 * renders even when cut (a voice's cost, not CUT's). A modulation lane costs LANE, + LBIND per
 * extra binding (an all-slots lane has 4), + FOLLOW per followed source (shared), + BLEND for a
 * blend binding on a slot whose chain has no split.
 */
enum eng_cy { ENG_CY_FILTER, ENG_CY_SCOOP, ENG_CY_MIDS, ENG_CY_COLOR, ENG_CY_VERB,
	      ENG_CY_WAH, ENG_CY_DUCK, ENG_CY_BREP, ENG_CY_LIMIT, ENG_CY_SEND, ENG_CY_BLEND,
	      ENG_CY_LR2, ENG_CY_LR4, ENG_CY_OVERHEAD, ENG_CY_VOICE, ENG_CY_RESAMPLE,
	      ENG_CY_XFADE, ENG_CY_CUT, ENG_CY_SHIFT, ENG_CY_SHIFT2, ENG_CY_GRAIN, ENG_CY_WARP,
	      ENG_CY_GSRC, ENG_CY_PAD, ENG_CY_PLUCK, ENG_CY_HARM, ENG_CY_SARP, ENG_CY_LANE,
	      ENG_CY_LBIND, ENG_CY_FOLLOW, ENG_CY_GSPR, ENG_CY_USB, ENG_CY_LIVE,
	      ENG_CY_BTAPE, ENG_CY_BCRUSH, ENG_CY_BWASH, /* the brake, by style (ENG_BRAKE_*) */
	      ENG_CY_UP,   /* the 24 -> 48 kHz upsampler (a 24 kHz block) */
	      ENG_CY_VDEC, /* a lo-fi voice's decode: what a 24 kHz block does not halve */
	      ENG_CY_MIDI, /* a USB-MIDI clock (24 ppqn): the USB stack's wake-ups, while it holds */
	      ENG_CY_N };
/* The brake's sound (eng_cfg.brake, the tuning record's brake_style): the whole mix on the
 * master bus. Values only append; an unknown one plays tape.
 */
enum { ENG_BRAKE_TAPE, ENG_BRAKE_CRUSH, ENG_BRAKE_WASH, ENG_BRAKE_N };
extern const uint16_t eng_cycles[ENG_CY_N];
#define ENG_CPU_FRAME 1333 /* cycles per 48 kHz frame at 64 MHz */

/* A chain record (song header, 48 B; CONTRACTS §12.2) unpacked. */
struct eng_chain {
	uint8_t type[4];             /* node types, 0 = empty */
	uint8_t on;                  /* on-at-start bits, node 1 = bit 0 */
	uint8_t xo, split, xf;       /* crossover 0 off / 1 LR2 / 2 LR4, split 0-4, frequency */
	uint8_t blend;               /* 0 = clean .. 255 = dirty */
	uint8_t grid[4];             /* chance grid: 1/32, 1/16, 1/8, 1/4 beat, 1 beat, 1 bar */
	uint8_t param[4][ENG_KNOBS]; /* p1-p8, vol */
	uint8_t capture;             /* granular capture source */
	uint8_t gtex;                /* granular texture (fx.h: timing, spread, pitch, reverse) */
	uint16_t tag;               /* preset tag (studio display) */
};

struct eng_ev {
	uint8_t type, a;
	uint16_t v;
};

/* The set record (CONTRACTS §12.4): the catalog entry with the set flag, up to 25 blocks, read
 * only. Block 0:
 *   0  magic "SP1LSET1"
 *   8  4 lane records x 16 B (below)
 *   72 transient threshold, 0.5 dB steps above the slow follower (0 = 12: +6 dB)
 *   73 transient floor, -dBFS (0 = 40)
 *   74 settings, 0 = the device's own value: snap (1 on, 2 off), snap grid (1 + ENG_G*), late
 *      window ms, rocker hold (1 + ENG_HOLD_*), chord source (1 + ENG_SRC_*), pickup hint (1 on,
 *      2 off); 80 u32 project tempo (Q16.16, 0 = none: the lead's); 84 capture (1 stereo, 2
 *      mono); 85-91 settings of later phases (written, not read yet)
 *   92 u16 set-list items, 94 u8 scenes, 95 0; 96 8 saved shapes x 8 B (p1-p4, morph, rate,
 *      0, 0: the studio's library; a scene's lane override carries its shape inline)
 *   160 u32 crc32 of the set-list items (blocks 1-8, items x 16 B)
 *   508 crc32 of bytes 0-507
 * Blocks 1-8: the set list (main.c resolves it into eng_items), blocks 9-24: scenes (below).
 * A lane record: src (ENG_LS_*), rate (bits 0-2: 4 bars, 2 bars, 1 bar, 1/2, 1/4, 1/8, 1/16,
 * 1/32; bit 3 triplet), depth (int8, 1/8 steps, -8..8, 0 = off), bind (ENG_LB_*), slot (0-3,
 * 4 = all slots: volume, DJ, send, blend; a node binding on 4 = that effect on the master,
 * node = its type 1-6), node (0-3), param (knob 0-8; chord: 0 level, 1 tone), p1-p4 (the
 * shape), morph (0 step .. 255 smooth), f2-f4 (source params), 0.
 *   follower  f2 source (5 zones: slot 1-4, master), f3 attack 2-200 ms, f4 release 10 ms-2 s
 *   random    f2 smooth (0 sample and hold .. 255 a glide over the whole step)
 *   envelope  f2 trigger (5 zones: grid, transient on slot 1-4), f3 attack 0-500 ms, f4 decay
 *             10 ms-4 s
 * No set record (or a bad one): 4 shape lanes, unbound (drawable, silent).
 */
#define ENG_LANES     4
/* The wash's movers (set bytes 501-506, 2 B each; 0 0 = off, a set from before them): three
 * free-running slow modulators that keep a held wash from standing still. Byte 0: the shape (bits
 * 0-2, ENG_MV_*) and the amount (bits 3-7, 0-31); byte 1: what it moves (bits 0-2, ENG_MT_*) and
 * the period (bits 3-7: 0.3 s x 200^(n / 31), to 60 s). They run on the engine's block count:
 * never reset by a loop, a seek, a stop or a level change.
 */
#define ENG_MOVERS    3
enum { ENG_MV_OFF, ENG_MV_SINE, ENG_MV_SAW, ENG_MV_SQUARE, ENG_MV_RANDOM };
/* the washed stems' level (down to -12 dB), their pan (odd and even slots apart), their filter
 * (the slots' DJ filter, down from open); the space's wet, the color's amounts, the ring's wet
 * (each +- half of where its fader has it: a device at its bottom stays off)
 */
enum { ENG_MT_NONE, ENG_MT_LEVEL, ENG_MT_PAN, ENG_MT_FILTER, ENG_MT_SPACE, ENG_MT_COLOR, ENG_MT_RING };
struct eng_mover {
	uint8_t shape, target;
	bool on;      /* admitted */
	uint32_t inc; /* its phase's step a block, Q32 */
	float amt;    /* 0 .. 1 */
};
#define ENG_LANE_REC  16
#define ENG_SET_MAGIC "SP1LSET1"
#define ENG_DRAWS     48 /* the device draws record: "SLD1", u32 set id, 4 x 8 B, u32 crc32 */
enum { ENG_LS_OFF, ENG_LS_SHAPE, ENG_LS_FOLLOW, ENG_LS_RANDOM, ENG_LS_ENV };
enum { ENG_LB_NONE, ENG_LB_VOL, ENG_LB_DJ, ENG_LB_SEND, ENG_LB_BLEND, ENG_LB_MACRO,
       ENG_LB_NODE, ENG_LB_CHORD, ENG_LB_PAN };
#define ENG_SET_ITEMS  1  /* first block of the set list, 32 items a block */
#define ENG_SET_SCENES 9  /* first scene block */
#define ENG_SCENES     16
#define ENG_SET_BLOCKS (ENG_SET_SCENES + ENG_SCENES)

/* A scene (one block, CONTRACTS §12.4): magic "SP1LSCN1"; 8: 4 slots x 16 B {u32 uid, u32
 * start, u32 len (the song's catalog extent; len 0 = empty), u8 stem, u8 flags (ENG_SF_*), u8
 * macro position, 0}; 72 u32 bpm (Q16.16, 0 = keep; ignored under a project tempo); 76 u8 lead
 * slot (255 = by majority), u8 loop (0 keep, 1 off, 2+ = on, a beat x 2^(loop - 7)), u8 lane
 * mask, 0; 80 4 chain records (48 B); 272 4 lane records; 508 crc32. Recall = take all on the
 * cued scene from the next bar, by the set's transition (eng_cfg.scene_take). An empty slot,
 * or one whose song (uid) is missing, keeps what plays. No volume.
 */
enum { ENG_SF_REV = 1, ENG_SF_HALF = 2, ENG_SF_KEEP = 4, ENG_SF_CHAIN = 8 };
struct eng_scene {
	int16_t item;      /* the set-list item held, -1 = none */
	uint8_t st;        /* 0 none, 1 wanted, 2 ok, 3 bad */
	uint8_t fire;      /* slots whose switch in the take's roll has not fired yet (bits) */
	uint8_t pend;      /* slots whose chain + macro wait for the new stem (bits) */
	uint8_t lead, loop, lmask;
	uint32_t bpm;
	struct {
		uint32_t lba, blocks, uid;
		uint8_t stem, flags, mac;
		int8_t tl;     /* its timeline; -1 none (keep), -2 header wanted, -3 missing */
	} s[ENG_SLOTS];
	uint8_t chain[ENG_SLOTS][48];
	uint8_t lane[ENG_LANES][ENG_LANE_REC];
};

struct eng_lane {
	uint8_t rec[ENG_LANE_REC]; /* the set's record, with the device draws over it */
	bool on;                   /* admitted and bound */
	bool idle;                 /* refused a relatch (the send bus): inert until reloaded */
	float v;                   /* source value 0..1 this block */
	float env;                 /* follower / envelope state */
	float ca, cr;              /* one-pole coefficients per block: attack, release / decay */
	uint8_t est;               /* envelope: 0 idle, 1 attack, 2 decay */
	float ra, rb;              /* random: this step's value, the next one */
	uint32_t rng;
	int64_t k;                 /* the step index of the last block */
};

/* A followed source: slot 1-4 or the master. */
struct eng_fol {
	float pk;           /* this block's peak (sample units, before slot gain and inserts) */
	float lvl;          /* the last block's peak, -48..0 dBFS -> 0..1 */
	float fast, slow;   /* the transient detector's one-poles (linear) */
	uint32_t hold;      /* hold-off: no trigger before this block */
	bool trig;          /* a transient in the last block */
};

/* Snap grids: master clock divisions (beat, 1/8, 1/16, 1/32 and their triplets). */
enum { ENG_G4, ENG_G8, ENG_G16, ENG_G32, ENG_G4T, ENG_G8T, ENG_G16T, ENG_G32T, ENG_GRIDS };

struct eng_port {
	void *ctx;
	/* Start reading n (<= ENG_READ_MAX) blocks at lba into dst; never blocks. Answer with
	 * eng_post_io(ENG_EV_READ) once done.
	 */
	void (*read)(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst);
	void (*playing)(void *ctx, bool on); /* transport started / stopped */
	void (*poweroff)(void *ctx);         /* the app powers off (stopped, Function 4 s) */
	/* optional: every applied input event with its block (sim traces, tests) */
	void (*trace)(void *ctx, uint32_t block, const struct eng_ev *ev);
	/* optional: jam.mode changed, or the ring wants draining / filling (wake the writer) */
	void (*jam)(void *ctx);
};

/* Snap strength (set byte 74): off = an action lands at the press; full = it waits for the
 * next grid point unless pressed within the late window after one; loose = a press within the
 * window before a point lands at the press too, so only a press far off is moved.
 */
enum { ENG_SNAP_OFF, ENG_SNAP_FULL, ENG_SNAP_LOOSE };

struct eng_cfg {
	uint32_t pair_blocks; /* vol pair window (CONFIG_SPRL_RESTART_PAIR_MS / 2) */
	uint8_t snap_on;      /* ENG_SNAP_*; defaults: full, 1/16, 30 ms */
	uint8_t snap_grid;
	uint8_t late_ms;
	bool pickup_hint;     /* default on */
	uint32_t speed_q16;   /* bench only: every slot's speed, 65536 = 1.0 (0.5..2.0) */
	uint32_t capacity;    /* read rate (blocks/s) until the port measures one */
	uint32_t seed;        /* the chance rolls' RNGs (one per action) start from it */
	uint16_t glide_ms;    /* shortest layer-switch glide (30) */
	uint16_t mac_pickup;  /* Function: a macro waits for a fader move this big, of 1023 (20) */	uint8_t budget_pct;   /* CPU cap, % of 1,333 cycles per frame (85) */
	uint8_t mv[2 * ENG_MOVERS]; /* the wash's movers, the set's bytes 501-506 (0: none) */
	uint16_t cost[ENG_CY_N]; /* cycles per frame (eng_cycles) */
	uint16_t rd_req_us;   /* eMMC read CPU, us per request (130) ... */
	uint16_t rd_blk_us;   /* ... + us per 512 B block (120): SPIM, measured */
	bool grain_mono;      /* unused since 0.17.0 (the granular window is mono) */
	uint8_t chord_src;    /* set setting: ENG_SRC_* (default song) */
	uint8_t rocker_hold;  /* set default: ENG_HOLD_* (default chords; ratchet: set byte 167); a song
			       * may override */
	bool mrec;            /* set setting: a jam records the master audio too (default off) */
	uint8_t scene_take;   /* set setting: a scene's take all, 0 roll (default), 1 all on the bar, 2 cut */
	uint8_t vroute;       /* set setting: ENG_VR_* key routing for a dead vol key (default stock) */
	uint8_t pads;         /* set setting: ENG_PAD_* what Function + Track plays (default chords) */
	uint8_t wsc[2][17];   /* set: the wash layer's devices (bytes 173 = 1, 178-184, 479-487, 497):
			       * ring (pitch, decay, tone, wet, waves, noise, rate), color (drive,
			       * wow, crush, tone), space (decay, tone, smear, time, wet), then the
			       * color's noise, each of 255: the device at its fader's top in its
			       * second scene. [1]: the second scene's own (185-191, 488-496, 499),
			       * read with wsc_two only
			       */
	bool wsc_on;          /* set byte 173 = 1 or 2: the set's devices, else the defaults */
	bool wsc_two;         /* set byte 173 = 2: a device's two scenes are two sounds, each the fader's whole travel */
	uint8_t w_entry;      /* set byte 175: the level Function + fwd held enters at, 0 = the deepest */
	uint8_t w_ramp;       /* set byte 174: that entry's ramp in quarter beats, 0 = 4 (a beat) */
	bool w_grp;           /* set byte 500 = 2: the wash layer's color and space are on the wash only (default: the whole mix) */
	uint8_t rk_tap;       /* set setting: ENG_RT_* the home rocker tap with no Play loop on (default the cue) */
	bool fn_brake;        /* set setting: Function + rwd held is the brake (default off) */
	uint8_t rk_atap;      /* set setting: ENG_RA_* the rocker tap after a chord strike (strum) */
	bool ch_wide;         /* set setting `chord layout` (byte 169): Tracks 1-4 strike degrees 1, 4, 5, 6
			       * and the pairs 2 / 3 / 7; off (default: a set from before it) = steps */
	uint8_t ch_f3;        /* set setting `chord fader 3` (byte 171): ENG_F3_* what fader 3 does after a
			       * strike (default bend: a set from before it) */
	uint8_t ch_cut;       /* set setting `chord replaces` (byte 170): a sounding chord cuts a slot,
			       * 0 off (default: a set from before it), 1 the "other" stem's */
	float live_hz;        /* the rate of the counter that stamps live packets (eng_live.now) */
	uint8_t brake;        /* ENG_BRAKE_* (tuning record: brake_style; default tape) */
	bool half;            /* a lo-fi mix runs at 24 kHz (tuning record: lofi_24k; default on) */
	uint16_t bed;         /* the lo-fi tape bed's level, 0 off (tuning record: bed_lvl; default ENG_BED_LVL) */
	uint8_t swing;        /* set setting: the 1/16 snap grid's off points, twelfths of a step later (0-4) */
	uint8_t ghold;        /* set setting: the granular mode's Track 4, 0 hold the song (default), 1 leave it */
	uint8_t gbars;        /* set setting: the held loop, 0 = 4 bars (default), 1 = 2, 2 = 1 */
	uint8_t gmac[ENG_GM_N][ENG_GM_REC]; /* set: the granular mode's macros and actions (above) */
	bool pair;            /* the vol pair decodes (tuning record: pair_mv set): with no key routing,
			       * the pair held 1 s is the stop and Function + Play held is not */
	bool jam_loop;        /* a replayed jam loops and the hand takes controls back (the device: on;
			       * default off: the renderer plays a jam once) */
};

/* One set-list item: a song's extent on the card (its header block, then its stems), a scene
 * block (blocks 1), or nothing (a separator, a jam until they play, a song that is gone: the
 * cue steps over it). swap: a song's role swap, 2 bits per slot (the role slot n takes), 0 =
 * none.
 */
enum { ENG_IT_SONG, ENG_IT_SCENE, ENG_IT_NONE, ENG_IT_JAM }; /* a jam: lba = its block 0 */
struct eng_item {
	uint32_t lba : 28, kind : 4;
	uint32_t blocks : 24, swap : 8;
};

struct eng_song {
	uint32_t uid;                        /* the header's crc32 (of bytes 0-507, at 508) */
	uint32_t lba, frames, bpm, downbeat; /* bpm Q16.16, 0 = no tempo */
	uint8_t beats_per_bar, tflags, roll;
	uint8_t sh;                          /* lo-fi: header rate 48 / 24 / 12 kHz = 0 / 1 / 2 */
	uint8_t hcue[12];                    /* hot cues: header bytes 36-47 (7 x 13 bits) */
	uint8_t mono;                        /* stems stored mono: bit n stem n (header byte 197) */
	uint8_t hiss;                        /* lo-fi: the tape bed on the master while this song leads, 0 off */
	uint8_t key;                         /* tonic 0-11, bit 7 minor */
	bool nokey;                          /* no key known (header byte 30, its confidence, 0) */
	uint8_t chord[16];                   /* chord sound: type, params[15] */
	uint32_t notes;                      /* note track: first block (from the song), 0 = none */
	uint16_t notes_len;
	uint8_t notes_bits;                  /* stems analyzed (bits 0-3), bit 4 = 50 ms segments */
	/* The baked speeds (header byte 199): the stems again at a song speed's step, played at x 1.
	 * bit k = step eng_spd_step[k] is there (every stem of the song), bit 7 = pitch kept (else
	 * tape-style); the tracks lie one after the other from eng_spd_lba, the steps up, at a step
	 * the stems in order, each eng_spd_blocks long, then the wash's tracks in their order, each
	 * eng_spd_wblocks long.
	 */
	uint8_t spd;
	uint32_t cue;                        /* cue bar (0 = bar 1) */
	uint32_t bake;                       /* the baked wash: its first track's block (absolute) */
	uint32_t blen : 24, nbake : 4, bgrp : 4; /* a track's blocks, the levels (0 none), the washed stems (bit n stem n):
						  * a track a washed stem and level, stem by stem, each its levels up
						  */
	struct {
		uint32_t lba, blocks; /* absolute; 0 blocks = no stem */
		float gain;           /* header trim */
		uint8_t role;
		int8_t pan;           /* -31 (left) .. 31 (right), 0 = center (header 505, 6 bits a stem) */
		uint8_t sh;           /* its lo-fi shift (version 2: byte 198; version 1: the song's) */
		uint8_t chain[48];    /* chain record (all zero = the default chain) */
		uint8_t macro[25];    /* flavor macro record (flags bit0 0 = the role default) */
	} stem[ENG_SLOTS];
};

/* A song's timeline: all its voices share it (stems stay aligned). */
struct eng_tl {
	struct eng_song song;
	bool used;
	bool run;         /* started: advances from master frame run_at */
	bool lp;          /* inside the master loop */
	int8_t bstep;     /* its stems are read at this baked speed step (0: the song's own): S, la, lz and
			   * its voices count that track's frames, 65536 / the step's ratio a song frame
			   */
	int64_t run_at;
	int64_t S;        /* song frame */
	uint32_t sfrac;
	uint64_t inc_q;   /* song frames per output frame, Q32.32 (tempo ratio x speed) */
	int64_t la, lz;   /* master loop window, song frames */
	struct {          /* the note track's header block */
		uint8_t st;       /* 0 not read, 1 reading, 2 ok, 3 none / bad */
		int8_t tune;      /* cents against A440 */
		uint16_t at[4], len[4]; /* per stem: first block in the extent (0 = none), blocks */
	} nt;
};

struct eng_q {
	struct eng_ev ev[ENG_QLEN];
	atomic_uint head, tail;
};

/* A per-sample linear ramp of a 0..1 value that ends exactly on its target. */
struct eng_ramp {
	float v, dv, tgt;
	uint32_t left;
};

struct eng_voice {
	uint8_t (*blk)[512];    /* ncache blocks */
	uint8_t ncache, npath;  /* cache size, blocks kept ahead on the play path */
	int32_t tag[ENG_CACHE]; /* source block in this slot, -1 = empty */
	uint8_t st[ENG_CACHE];  /* 0 empty, 1 pending, 2 ready */
	int16_t dec[ENG_FPB * 2];
	int32_t dec_id;
	struct adpcm_dec ds; /* dec_id's decode so far (ds.k frames): decoded as it plays */
	uint8_t dsl;    /* the cache slot dec_id is decoded from */
	uint8_t sh;     /* lo-fi: a stored frame plays 2^sh song frames (the song's rate) */
	bool mono;      /* its stem is stored mono: the left channel decoded into both */
	int8_t tl;      /* song timeline, -1 = free voice */
	uint8_t stem, slot;
	uint8_t bk;     /* the bake level it reads in its stem's place (0: the stem), + 0x80 in the freeze's loop */
	/* Its slot reversed: it plays a loop of its track backward, down to ra and on from rl above
	 * it. (The loop's fields sit where the struct had holes: it is no larger for them.)
	 */
	uint16_t rq;    /* the loop's length: the part of a frame, Q0.16 */
	uint16_t rf;    /* ... what of it is carried from pass to pass: the loop keeps the bars' time */
	int64_t start;  /* master frame a held voice starts on */
	uint32_t lba, frames;   /* its track: the first block, its frames at the song's rate (0: no track) */
	float trim;
	int32_t ra;     /* the reversed loop's start, a track frame: at or below it the voice jumps on by rl */
	int64_t ipos;   /* source frame of h[1] */
	uint32_t frac;  /* Q0.32 between h[1] and h[2] */
	float h[4][2];  /* frames ipos - dir .. ipos + 2 dir */
	int8_t dir;
	bool under;     /* underrun: fading out, waiting for data */
	bool fill;      /* new voice: silent until its ring is full (not an underrun) */
	bool hold;      /* allocated for a switch that has not fired yet */
	bool det;       /* detached from its timeline (brake) */
	bool br;        /* beat repeat: loops the window in eng.brp */
	bool stale;     /* silent (cut): ipos runs on, h is filled again when it sounds */
	uint8_t rj;     /* un-reversed, still in the loop: it turns onto its song when the blocks there are read, in this many blocks at the latest; 0: no */
	float uf;       /* underrun fade gain */
	float ufd;
	uint32_t rl;    /* the reversed loop's length, whole track frames (whole bars: with rq); 0: not in such a loop */
};

struct eng_slot {
	struct eng_ramp vol;  /* fader value 0..1 (gain = v^2) */
	struct eng_ramp lvol; /* the lanes' offset on it, ramped per block */
	struct eng_ramp mute; /* 1 = audible */
	bool wait;            /* layer switch: hold until the fader moves */
	bool glide;           /* gliding to the next grid point */
	bool scale;           /* back from a layer: the volume moves by the fader's travel left */
	uint16_t sp0;         /* ... from this position (FAD_NOISE behind the readings) */
	uint64_t glide_end;   /* output frame */
	uint16_t fref;        /* fader position at the layer switch */
	uint16_t ftouch;      /* last position that counted as a touch */
	bool cut, pre, setup;
	bool rev, half, prev, phalf; /* state, and toggles pending for the drop */
	bool stolen;          /* cut, it gave up a chain or macro instance: asked again at the un-cut */
	uint32_t tdown;

	/* transitions: voice a plays, b comes in; x = crossfade 0 (a) .. 1 (b), equal power */
	int8_t va, vb;
	struct eng_ramp x;
	uint32_t xlen;        /* auto crossfade: frames for 0 -> 1 */
	uint8_t xown;         /* X_* in engine.c: who moves x */
	bool xroll;           /* the crossfade is a roll step (parks when the roll pauses) */
	bool xwait;           /* mix-in entry pickup: inert until the fader crosses x */
	bool xdead;           /* mix-in: refused, the fader is inert until the next entry */
	bool noroll;          /* moved by hand in this mix-in: off the roll queue */
	int8_t ptl;           /* previous source, -1 = none */
	uint8_t pstem;
	int8_t rtl;           /* the rwd target: the previous source at the mix-in entry */
	uint8_t rstem;

	/* flavor macro (Function + fader): absolute 0..1, bottom zone = dry */
	struct eng_ramp mac;
	bool mwait, mglide;   /* layer switch: hold until the fader moves, then glide */
	uint64_t mglide_end;
	uint16_t mref;
	bool mout;            /* out of the bottom zone: its nodes are engaged */
	bool mbr;             /* inside the beat repeat target's zone */
	uint8_t mno;          /* targets refused this excursion (bits) */
	uint32_t mkey;        /* the macro at rest: what its targets gave (engine.c mac_step), 0 none */
	float rdj, rpan;
	int8_t mtl;           /* the source the macro / chain below came from */
	uint8_t mstem;
	struct eng_mt {
		uint8_t kind, node, param, curve;
		uint8_t t0, t1, from, to; /* zone (travel) and values (knobs), / 255 */
	} mt[ENG_MT];
	uint8_t nmt;
	float dj;             /* filter DJ value -1..1 (0 = off) */
	float send, sendv;    /* send level: target, value at the last block end */
	float pan;            /* pan -1..1 this block: the stem's, + its macro and lanes (0 = center) */
	float pnl, pnr;       /* the pan gains applied at the last block end, - 1 (0 = center) */

	/* the chain (node order, split, crossover) loaded from the stem or a scene override */
	uint8_t ch[48];       /* the live chain record */
	uint8_t ntype[4];     /* node types */
	uint8_t nparam[4][ENG_KNOBS];
	uint8_t ngrid[4];     /* chance grids */
	int8_t ninst[4];      /* the instance a node holds, -1 = bypassed */
	uint8_t split, xo;    /* split position 0-4, crossover */
	uint8_t sc;           /* split cost charged: 0 none, ENG_CY_BLEND / _LR2 / _LR4 */
	float rblend;         /* the chain's resting blend */
	float blend, blendv;  /* blend: target, value at the last block end */
	bool mblend;          /* a macro target holds the blend */
	uint8_t fade;         /* structural change: dirty path out 10 blocks, swap, in 10 */
	bool nxtv;            /* a chain waits for the fade's bottom */
	uint8_t nxt[48];
	float fg0, fg1;       /* this block's fade gain, start / end */
	struct fx_split sp;
};

/* An effect instance: bypassed (0 cycles) until latched on a target. */
struct eng_inst {
	int8_t tgt;     /* slot 0-3, ENG_TGT_MASTER, ENG_TGT_SEND; -1 = bypassed */
	int8_t by;      /* the slot whose macro engaged it, -1 = latched from outside, -2 = its
			 * target slot's chain (on at start) */
	bool on;        /* false: fading out (20 ms), then bypassed */
	bool guard;     /* the CPU guard faded it: no latch takes it until it is bypassed */
	bool quiet;     /* transparent this block (a filter at its center): skipped */
	uint8_t egn;    /* engage gain in tenths: 20 ms in / out */
	uint32_t seq;   /* latch order: the CPU guard fades the newest */
	float k[ENG_KNOBS];
	float kt[ENG_KNOBS]; /* a chain reload's knobs: k glides to them over a beat */
	uint32_t kleft;      /* blocks of that glide left */
};

/* The chord context: one Function hold's gestures and the sound they play. */
struct eng_chord {
	struct chord dsp;
	bool on;           /* admitted: the sound costs its cycles until it is silent */
	uint8_t type;      /* the sound (the lead's at the admission) */
	uint8_t prm[15];
	uint32_t seq;      /* latch order (the CPU guard) */
	bool armed;        /* a degree struck in this Function hold */
	uint8_t key, deg, zone;
	int8_t iv[4], hv[3], root;
	uint8_t vo[4];     /* the voicing, MIDI notes ascending */
	bool voiced;
	bool ql[2], qh[2]; /* vol- / vol+ quality: latched (tap), held */
	uint8_t dkeys;     /* Track keys of the struck degree still down */
	int8_t dfirst;     /* a degree's Track key a pair may complete, -1 = none */
	uint32_t dat;      /* its press block */
	bool cwait;        /* color: holds until fader 4 moves */
	uint16_t cref;
	struct eng_ramp bend; /* fader 3 position 0..1 (bend: 0.45-0.55 = 0; the chord filter: 1 = open) */
	bool bwait, bglide;
	uint8_t rate;      /* a rocker hold's step from fader 1 (arp rate code), 0 = the song's: the
			    * fader has not moved since the arm */
	uint8_t gate;      /* its tone length from fader 2, / 256 of the step, 0 = half */
	uint16_t fref[2];  /* faders 1 / 2 at the arm */
	uint64_t bend_end;
	uint16_t bref;
	int8_t rk;         /* the rocker key of a strum (armed), -1 */
	bool rkdead;       /* Function went up first: the rocker does nothing until it is up */
	uint32_t rk_at;    /* its press block */
	bool gated;        /* struck tones sound until the keys let go (and gate_min) */
	int8_t xs;         /* the slot the sounding chord cut (set setting `chord replaces`), -1 */
	/* the phrase: the degrees struck in this Function hold (the first 8, a nibble each), their
	 * count (bit 7: the last strike was past the 8th, not in it) and the step the next rocker
	 * press plays (0 again after every strike)
	 */
	uint8_t ph[4], phn, phi;
	uint64_t gate_min; /* output frame */
	uint8_t arp;       /* 0 off, 1 rocker hold (arpeggio / ratchet), 2 a stem arpeggio's degree pass */
	int8_t adir;
	bool amaster;      /* steps on the master grid (else output frames, Q32.32) */
	uint32_t astep;    /* the next step (the strum was step 0) */
	int64_t anext;     /* its master frame, or output frame Q32.32 */
	uint32_t arng;     /* the random pattern (seeded at init) */
	int8_t src;        /* track select / last touched: the picked slot, -1 */
	int8_t csrc;       /* the stem source slot of the sounding chord, -1 */
	uint8_t lpc;       /* the last confident note (from the key's tonic), its output frame */
	bool lok;
	uint64_t lat;
	uint32_t flash_src; /* Track n of a new source flashes twice: until block */
	int8_t flash_n;
};

/* A source voice's note-track windows: 2 blocks of 512 segments of its stem. */
struct eng_nwin {
	int8_t vn;         /* the voice, -1 = free */
	uint32_t song;     /* the song (its header lba) and stem the windows hold */
	uint8_t stem;
	int32_t blk[2];    /* block of the stem's track, -1 = empty */
	uint8_t st[2];     /* 0 empty, 1 reading, 2 ready */
};

struct eng_pend {
	uint8_t act; /* enum in engine.c */
	int8_t arg;
	int64_t at;  /* master frame it fires on */
	int64_t anchor;
};

/* Jams (CONTRACTS §12.5): a performance log, not audio. A jam is a start state (one block,
 * the scene layout + the clock and positions, ENG_JST_*) and the input events that followed,
 * each at its audio block. Recording (Function + Play tap) starts at the first block after the
 * next bar where nothing is in flight (stopped: the next block): the engine writes the start
 * state into port.jam_blk, re-seeds its RNGs from the jam seed and logs every key, fader, read
 * rate and CPU-guard event it applies (+ snap offsets, outcomes, a checkpoint every
 * ENG_JAM_CK blocks) into a byte ring the app drains to the card (eng_jam_get): a full ring
 * drops the event and counts it (jam.lost), audio never waits. Replay (a jam item taken from
 * the set list): a fresh engine, the start state recalled, rings filled, then the log the app
 * streams in (eng_jam_put) re-performed; live input is ignored but vol + / - and Function +
 * Play tap (stop). Checkpoints: crc16 over the fixed-point clock and positions, compared.
 *
 * The replay's loop (eng_cfg.jam_loop): a take recorded playing on a grid, with the songs, the
 * tempo and no MIDI clock at its end as at its start, does not stop at its end event: the mix
 * plays on to the next bar line (the take's span rounded up to whole bars) and there the start
 * state is put back in place, with no fresh engine (the effects' tails, the grains and the rings
 * carry over; the block count runs on): the log's keys let go, the clock, the songs' places (read
 * ahead of the bar; not read yet, or the log not in again: a bar later), the slots, the lanes,
 * the wash and its layer down, the RNG. The app feeds the log again from its first event
 * (jam.again). A pass that ends at another song speed takes the step back at its end event, by
 * the step's own rule, and loops on the first bar line after it has landed. Checkpoints and snap
 * offsets are compared on the first pass only. The others (a song changed, a tapped tempo, a
 * MIDI clock, stopped at the end) play once.
 *
 * The hand in such a replay: a key or fader is the hand's from its first press or move for the
 * rest of the replay (jam.taken, as in an overdub: the log's events for it are dropped, a key the
 * log holds then is held by the hand), and the loop point leaves alone what it controls: a
 * fader its slot's volume, macro and the layer's amount (the wash's level on fader 2); a Track
 * key its slot's cut, direction and speed and its scene; Function the layer, the wash and a
 * gesture loop; the rocker (either side takes both) the song speed; Play its loop. The vol keys
 * are the master volume and take nothing (the hand's steps stay over the loop point); Function
 * + Play tapped is the stop, and a Play pressed under the hand's Function goes no further. The
 * power-off hold never counts a Function the log holds.
 *
 * Event stream: uleb128 delta (blocks since the previous event) + code + payload:
 *   0x00-0x13 key (k << 1 | down) + zigzag uleb128 snap offset (snapped block - press block)
 *   0x14-0x17 fader n, int8 delta        0x18-0x1B fader n, u16 absolute
 *   0x1C read rate u16   0x1D cpu guard   0x1E nack (outcome)   0x1F underrun (outcome) u8 voice
 *   0x20 checkpoint u16  0x21 end
 *   0x22 tempo (outcome, applied on replay) u32 BPM Q16.16 (0: the clock let go)
 *   0x23 transport (outcome, applied on replay) u8 ENG_XP_*, u16 position (16ths), u16 frames
 *
 * Master record (eng_cfg.mrec, opt-in): arming takes voices 7-8 (free, or the arm nacks), + 2
 * voices of read rate and ENG_MREC_CY of the CPU budget, until the recording ends; the start
 * state carries it, so a replay admits under the same reserve. While recording, the output
 * (after the limiter) of every jam block goes through the greedy ADPCM encoder into a write
 * ring of ENG_MREC_RING blocks in voices 7-8's caches; the app writes them out (eng_mrec_*). A
 * ring full at a block start drops that block (jam.adrop) and the next block in the ring
 * carries the gap (bytes 3 + 7: u16 blocks dropped before it). The last block is padded with
 * silence when the recording ends.
 *
 * Overdub: armed with a jam cued, the arm waits for the take; the take replays the jam and
 * records a new one from the same start state (+ the reserve): every event applied, the log's
 * and the hand's. The first live event of a key or fader takes that control over for the rest
 * of the pass (the log's later events for it are dropped). The pass ends at the log's end or a
 * live Function + Play tap. It holds voices 7-8 (as the master record): its write ring
 * (ENG_OD_RING) and the app's block (eng_jam_odblk: the start state, then event blocks) are
 * the last two blocks of voice 8's cache, after the master record's ring.
 */
/* The renderer's taps (built with SP1LL_TAPS, never on the device): eng_tap[k] = the mix's
 * running sum (int16 units, before the master gain) just before direct slot n (D0 + n), after
 * the direct slots (CHORD: before the chord), before effect slot n's add (F0 + n: F0 = after the
 * chord), before the send return (SEND), the pre-master sum (PRE); OUT = the output after the
 * limiter (-1..1), MG = the master gain per frame. A stage's track = the difference of its taps.
 */
enum { ENG_TAP_D0, ENG_TAP_CHORD = 4, ENG_TAP_F0, ENG_TAP_SEND = 9, ENG_TAP_PRE, ENG_TAP_OUT,
       ENG_TAP_MG, ENG_TAPS };
#ifdef SP1LL_TAPS
extern float eng_tap[ENG_TAPS][2][ENG_BLOCK];
#endif
#define ENG_JAM_RING  256  /* the log's bounded queue (power of 2) */
#define ENG_OD_RING   512  /* the overdub's write ring (one cache block) */
#define ENG_MREC_RING 32   /* write ring blocks (16 KiB, 337 ms) */
/* cycles per frame the master record is admitted at: the encoder's loop on the M4 listing (72
 * instructions a frame, 11 of them IT, 8 loads); its writes' CPU is in the read cost (+ 2
 * voices). Re-baseline from the device's cycle meter (mean while recording - not).
 */
#define ENG_MREC_CY   70
/* the band bank on the grains: 10 bands at 24 kHz at either engine rate, so the same share of
 * the CPU at both and not halved at 24 kHz. ~16 instructions a band a 24 kHz sample, the
 * levels' 10 sines a block, the ceiling and the mix: an estimate (the host is no guide: the
 * recursion is latency-bound there). Re-baseline from the device's cycle meter.
 */
#define ENG_BANK_CY   200
/* the lo-fi tape bed on the master: a hash and a leaky integrator a frame (an estimate), and its
 * default level (eng_cfg.bed, the tuning record's bed_lvl): brown noise at about -58 dBFS rms
 * before the master volume
 */
#define ENG_BED_CY    12
#define ENG_BED_LVL   717
/* a slot panned off center (song header 505, a macro or lane target): 2 multiplies and the
 * gain ramp a frame, an estimate. Re-baseline from the device's cycle meter.
 */
#define ENG_PAN_CY    4
#define ENG_JAM_CK    512  /* blocks between checkpoints (~1 s) */
#define ENG_JST_MAGIC "SP1LJST1"
/* The stage profile (the app's CONFIG_SP1LL_STAGE_PROF build only, not a release image): the
 * render's cycles by stage, summed per block into eng_stage[] by the engine; the app supplies
 * the counter (eng_stage_now) and reads and clears the sums. A stage's own time excludes the
 * brackets inside it (the decode inside the voices, an effect inside its bus).
 */
enum { ENG_ST_CTL, ENG_ST_VOICE, ENG_ST_DEC, ENG_ST_CHORD, ENG_ST_SLOTS, ENG_ST_SEND, ENG_ST_MASTER,
       ENG_ST_GWRITE, ENG_ST_BANK, ENG_ST_WASH, ENG_ST_BED, ENG_ST_UP, ENG_ST_OUT, ENG_ST_TAIL,
       ENG_ST_FX, ENG_ST_N = ENG_ST_FX + ENG_FX_N };
#ifdef CONFIG_SP1LL_STAGE_PROF
extern uint32_t eng_stage[ENG_ST_N];
/* the stages of the dearest block since the app set the sum to 0 (cycles a block) */
extern uint32_t eng_stage_worst[ENG_ST_N], eng_stage_worst_sum;
uint32_t eng_stage_now(void);
#endif
/* The playback version a jam is keyed to (its header and index entry): + 1 with every change
 * that makes a recorded log replay differently (a gesture's meaning, a transition's timing, an
 * effect's sound). A jam of another version still plays: it may sound different. Before this
 * key, jams carried the crc32 of their image.
 */
#define ENG_PLAY_VER  31u
enum { ENG_JE_KEY = 0x00, ENG_JE_FDELTA = 0x14, ENG_JE_FABS = 0x18, ENG_JE_RATE = 0x1C,
       ENG_JE_CPU, ENG_JE_NACK, ENG_JE_UNDER, ENG_JE_CK, ENG_JE_END, ENG_JE_TEMPO, ENG_JE_XPORT };
/* transport outcomes (0x23): stop; locate the songs to a position; play from the located
 * position (+ the frames the clock was ahead); play on from here (+ those frames)
 */
enum { ENG_XP_STOP, ENG_XP_LOCATE, ENG_XP_PLAY, ENG_XP_CONT };
/* jam.mode: who owns what. The app's eMMC thread drains the ring in REC / RECEND (then commits
 * and sets jam.done), fills it in FILL / PLAY (jam.lba / blocks, a new jam.gen each take).
 */
enum { ENG_JAM_IDLE, ENG_JAM_ARMED, ENG_JAM_REC, ENG_JAM_RECEND, ENG_JAM_LOAD, ENG_JAM_FILL,
       ENG_JAM_PLAY };
struct eng_jam {
	uint8_t ring[ENG_JAM_RING];
	atomic_uint head, tail;
	volatile uint8_t mode;
	volatile bool room;     /* app: the pool takes a jam (else arming nacks) */
	volatile bool done;     /* app: RECEND committed */
	volatile bool eof;      /* app: the whole log is in the ring */
	volatile bool again;    /* engine: the log once more from its first event (app: eof off, then this) */
	volatile uint32_t gen;  /* + 1 at each record start and each take */
	uint8_t *blk;           /* app: 512 B the start state is written to (record start) */
	uint32_t lba, blocks;   /* the jam taken (its block 0, length) */
	uint32_t at, last;      /* blocks since the start, block of the last event */
	uint32_t blk0;          /* engine block of the start */
	union {
		int64_t bar;    /* armed: the bar it starts after; a take: the bar it lands on */
		uint32_t wlast; /* overdub (never armed meanwhile): the new log's last event block */
	};
	int64_t snap;           /* the snapped point a key event queued, INT64_MIN = none */
	uint32_t seed;          /* RNG root of the jam */
	uint32_t lost;          /* events dropped (ring full) */
	uint32_t ck, ck_bad, first_bad, late, snap_bad; /* replay checks: checkpoints compared, ... */
	uint16_t fv[ENG_SLOTS]; /* the last logged fader values */
	uint16_t item;          /* the jam item taken */
	uint8_t lkeys;          /* replay: live Function / Play / vol keys (bits 0-3); 4: that Play was
				 * pressed under the hand's Function (the stop's: not the engine's) */
	uint8_t lp;             /* a looping replay: bit 0 past its end event (it waits for the loop point),
				 * 2 in a later pass, bit 2 the take ended on a bar line or in the late
				 * window after it (the loop ends on that line) */
	uint8_t aim;            /* ... the loop point it aims at then: blocks after that line (the pass
				 * begins as far into the take) */
	int8_t hvol;            /* replay: the master volume steps the hand made */
	bool run;               /* replay: the recorded transport was playing at the start */
	uint8_t want;           /* eng_jam_take: 1 take the cued jam once it is read, 2 at bar */
	volatile uint8_t od;    /* overdub: 0 none, 1 the log, 2 the log + the master record */
	uint16_t taken;         /* overdub, a looping replay: controls the hand took over (keys 0-9, faders 10-13) */
	uint32_t lplay, flash_saved;
	uint32_t lpair;         /* replay: the block the hand's vol pair went down (0: not both held) */
	/* master record: 0 off, 1 voices 7-8 reserved (armed, a replay of a jam that had it),
	 * 2 recording (reserved + encoding into the write ring)
	 */
	volatile uint8_t ar;
	bool askip;             /* the block being encoded is dropped (the ring was full) */
	uint16_t agap;          /* blocks dropped since the last one in the ring */
	uint32_t adrop;         /* blocks dropped in all */
	struct adpcm_enc enc;
	atomic_uint ahead, atail; /* write ring blocks: encoded (engine), written (app) */
	atomic_uint oh, ot;     /* overdub: its write ring */
};

/* Gesture loops: a phrase of control moves, repeated on the bar clock while the hands play on.
 * A rocker side held (the mix-in layer), then Function pressed: fwd = a take (it starts on the
 * bar line: at once inside the late window after one, else armed until the next; the same press
 * again closes it on the bar line by the same rule, and it loops; ENG_GL_BARS bars at most: it
 * closes by itself), rwd = the loop goes on the snap grid (a take: at once). A take keeps what
 * the controls did, not the keys: a slot's cut, its volume and its macro (a ride keeps a point a
 * 1/16, played back as lines between them), its punch, a hot cue jump, a roll pad's loop; each
 * at its place in the bar clock (ENG_GL_TPB ticks a beat), so a tempo change keeps it on the
 * grid. A control the hand moves while the loop plays is the hand's until the loop's next pass
 * (a punch the loop holds lets go first; a key still down or a fader still moving at the wrap
 * keeps it one pass more). A full take (ENG_GL_EV events, 9 of them kept for the releases of
 * what is held) nacks once and keeps what it has. The loop is the engine's state: a jam's log
 * holds the keys and faders that made it, a replay makes it again; a recording waits for a
 * loop to go before it starts (its start state holds none). Stopped: it goes.
 */
#define ENG_GL_EV   128
#define ENG_GL_TPB  256
#define ENG_GL_BARS 8
enum { ENG_GL_OFF, ENG_GL_ARM, ENG_GL_REC, ENG_GL_END, ENG_GL_PLAY };
struct eng_gl {
	uint32_t ev[ENG_GL_EV]; /* tick << 15 | control << 10 | value, in time order */
	uint32_t pos;           /* ticks into the take / the pass at this block */
	uint32_t taken;         /* playing: the controls the hand has this pass (bits) */
	uint32_t held;          /* a take: the controls on; playing: what the loop holds on (bits) */
	uint32_t hand;          /* the hand's last fader move (block) */
	uint16_t cur;           /* ticks into the bar at the last block */
	uint8_t st;             /* ENG_GL_*: off, armed for the bar, taking, closing on the bar, playing */
	uint8_t n, i;           /* events; the next one to play */
	uint8_t bar, bars;      /* the bar of the take / the pass; the loop's length */
	uint8_t cut0;           /* the cuts when the take began (bits): back when the loop goes */
	bool full, self;        /* the take is full; the loop is acting (not the hand) */
};

/* Live input (USB audio in, one stereo pair; live.h). The app's USB class posts ENG_EV_USB
 * when the host opens or closes the stream: the stream is armed when the mix fits the budget,
 * else refused with a nack and tried again each second. Armed, Function + vol- on the first item
 * cues the live entry ("usb 1-2", before song 1): admitted when the stream's CPU (ENG_CY_USB,
 * the stock USB driver's thread wake-ups) fits, else a nack; the app receives packets only while
 * cued or taken (otherwise the driver never wakes for them). A mix-in Track n tap then takes it
 * into slot n: a free voice (1-6) lends 4 cache blocks (the jitter buffer, played directly:
 * no codec) and the live voice costs ENG_CY_LIVE (<= a VOICE: it replaces the slot's stem, whose
 * cost is not counted), the slot's stored voice fades out (5 ms). Over the budget all the same
 * (the mix already was), the take sheds in the CPU guard's order instead of refusing (no free
 * voice: a nack). Taken again into another slot it moves (a 2 ms dip). Any
 * switch into the slot (a mix-in, a roll, a scene) releases it (2 ms fade). A live slot sounds
 * whether the transport runs or not: fader, cut, chain and sends as a stored slot. Host stop:
 * the slot fades and waits. Jams do not capture it yet (a replay start releases it).
 */
struct eng_live {
	struct live l;          /* l.in is the USB side's (live_put) */
	volatile uint32_t now;  /* app: the counter at this block's claim */
	int8_t vn;              /* the voice whose cache it holds, -1 = none */
	int8_t slot, to;        /* the slot it sounds in, the slot it goes to (-1 = release) */
	int8_t drop;            /* the stored voice fading out under a take, -1 = none */
	volatile bool want;     /* the host's stream is open */
	volatile bool armed;    /* ... and admitted: the app receives packets */
	bool cued, freeing;
	uint32_t retry, drop_at, refused;
};

/* USB-MIDI in (the clock and the transport; notes and CCs are not taken). The app's USB thread
 * puts System Real Time / Song Position messages with its counter (eng_midi_put; the counter of
 * eng_live.now, at eng_cfg.live_hz); each block drains them at its claim, so a clock's time is
 * known to the frame. A clock (0xF8, 24 ppqn) holds the master BPM over the tap, the project
 * and the lead (a least-squares fit of the clocks' times, growing to ENG_CK_MEM clocks, then a
 * fixed alpha-beta tracker), committed at most twice a second (+ 3 times in the first beat)
 * keeping the grid continuous; while playing, each commit trims the BPM (up to 4 %) to pull
 * the beat onto every 24th clock. Start: the songs locate to bar 1 and play on the next clock;
 * Continue: play on the next clock (from a Song Position if one came while stopped); Stop:
 * stop. No clock for ENG_CK_LOST blocks: the clock lets go (the master glides back to the
 * project tempo or the lead's BPM over 2 bars). Taps nack while it holds. Every commit and
 * transport change is a jam outcome (0x22, 0x23): a replay applies them, never the live clock.
 */
#define ENG_MIDI_Q  8
#define ENG_CK_MEM  96              /* clocks the fit grows to (4 beats) */
#define ENG_CK_LOST ENG_MS(250)     /* blocks without a clock: it is gone */
struct eng_midi {
	struct {
		uint32_t t;  /* the app's counter at its arrival */
		uint16_t pos; /* Song Position: 16ths */
		uint8_t st;  /* status byte */
	} q[ENG_MIDI_Q];
	atomic_uint head, tail;
	uint32_t lost;  /* a full queue: dropped */
};

/* Which rule a refusal (the double flash) met, struct eng_nk why. */
enum { ENG_NK_NONE,
       ENG_NK_CPU,   /* over the cycle budget: ask is the model's total with what was asked for */
       ENG_NK_READ,  /* the card's read rate has no room for the voice */
       ENG_NK_VOICE, /* no voice (or song timeline) is free */
       ENG_NK_SONG,  /* a song, scene or jam is missing, broken or still loading */
       ENG_NK_FULL,  /* the jam pool or a take is full, or the last jam is still being saved */
       ENG_NK_BUSY,  /* the effect is held elsewhere (another target, the guard, the wash's window) */
       ENG_NK_GUARD, /* the CPU guard took it (a measured overload) */
       ENG_NK_STATE, /* not while it stands as it does (stopped, no tempo, a loop or a clock holds it) */
       ENG_NK_EMPTY, /* nothing there to act on (an empty cue, no grains, no chord source) */
       ENG_NK_RANGE, /* the end of its range */
       ENG_NK_APP,   /* the app's (eng_nack: a bad tuning record at boot) */
       ENG_NK_N };
/* The last refusal, in the 6 bytes that held its line and the padding before it. */
struct eng_nk {
	uint16_t line : 14; /* where in engine.c */
	uint16_t wash : 2;  /* inside a baked wash's move: 1 no stem had gone yet, 2 on its way */
	uint16_t why : 4;   /* ENG_NK_* */
	uint16_t ask : 12;  /* ENG_NK_CPU: cycles a frame, against the cap */
	uint16_t over : 12; /* the last request over the cap, until its refusal takes it (ask) */
};
_Static_assert(sizeof(struct eng_nk) == 6, "struct eng_nk: 6 bytes");
_Static_assert(ENG_NK_N <= 16, "struct eng_nk why: 4 bits");

struct eng {
	struct eng_port port;
	struct eng_cfg cfg;
	struct eng_q qin, qio;
	struct eng_live lv;     /* kept across a replay's fresh start, like the jam */
	struct eng_jam jam;     /* kept across a replay's fresh start (with everything above) */
	struct eng_midi mi;     /* USB-MIDI in (kept: the USB thread's) */

	/* songs, set list, cue */
	struct eng_tl tl[ENG_SONGS];
	int8_t lead, cue;       /* timelines, -1 = none */
	const struct eng_item *items;
	uint16_t nitems, cue_idx;
	int32_t hdr_want;       /* set-list item whose header is wanted, -1 = none */

	uint32_t blk;   /* audio blocks rendered */
	uint64_t T;     /* output frames = blk * ENG_BLOCK */
	/* The engine's rate this block (eng_hs: 1 = 24 kHz while every voice sounding is lo-fi
	 * and no live input plays): the block renders ENG_BLOCK >> hs frames, each 2^hs output
	 * frames (positions, the clock and every time stay in 48 kHz frames); one half-band
	 * upsampler takes the mix to 48 kHz before the master gain and the limiter. The chord
	 * sound renders at 48 kHz and is decimated in.
	 */
	uint8_t hs;
	float up[2][2 * ENG_UP_K - 1];     /* the upsampler's input history */
	float cdn[4 * ENG_DN_K - 2];       /* the chord decimator's (mono) */
	int64_t M;      /* master clock, frames, runs while playing */
	uint32_t bpm;   /* master BPM, Q16.16 (0 = no tempo) */
	uint64_t beat_q; /* master beat, Q32.32 frames (0 = no tempo) */
	int64_t g0_q;    /* grid origin (a beat point), Q32.32 master frames */
	uint8_t g0_k;   /* beat in the bar at the grid origin */
	uint8_t bpb;    /* beats per bar (the lead's) */
	uint32_t bpm_tgt;
	uint8_t bpm_steps; /* lead change: glide steps left, one per beat */
	bool land;         /* inside a count: the songs at the tempo the step on its way lands on */
	bool spd_turn;     /* the step on its way is a song speed's: where it lands the songs go to that speed's tracks */
	uint8_t spd_dip;   /* slots cut for it (bit n), until their voices' rings are full on the new track */
	bool rst;          /* the reset (Play tapped three times) rides it: loop off, the slots at full speed forward where it lands */
	uint8_t spd_beats; /* beats it has waited for its tracks to be read (not in a brake); SPD_NET: it lands all the same */
	bool started;   /* the master grid origin is set */

	/* transport */
	bool playing;
	struct eng_ramp tg; /* transport fade */

	/* master loop */
	bool loop_on, loop_latch, loop_mom;
	bool rew;       /* the songs ended: rewind once the stop has faded */
	int8_t loop_e;  /* length = beat * 2^loop_e */

	/* transitions */
	int8_t mixdir;  /* mix-in: +1 fwd (toward the cue), -1 rwd (back to previous sources) */
	bool mix_touched;
	uint8_t roll;   /* ROLL_* in engine.c */
	bool roll_again; /* its step was refused and waits for the next bar: tried again in silence (roll_shh) */
	bool roll_shh;
	bool next_up;   /* a song ended: the next one of the list is on its way (song_next) */
	int8_t rolldir;
	uint32_t roll_idle; /* block the roll's idle bar counts from */
	int8_t spd_i;        /* the song speed's step, -3 .. 3 (engine.c spd_tab), 0 = x 1 */
	uint16_t spd_show;   /* blocks the Play row still shows it for, from a step's landing */
	uint32_t spd_base;   /* the master tempo the steps scale (Q16.16) */
	uint32_t spd_hold;   /* the block the guard's hold on the steps away from x 1 ends (0: none) */
	uint32_t brk_arm;    /* block a held Function + rwd starts the brake at (0: none) */
	uint8_t tape;   /* TAPE_* in engine.c: the brake and its start */
	uint32_t tape_t, tape_T; /* frames into the ramp, ramp length */
	float tape_v, tape_v0;   /* tape speed (0 .. 1) */
	struct {                 /* the brake on the master bus (engine.c: brake) */
		uint8_t st;          /* ENG_BRAKE_* while the tape is not off */
		bool src;            /* rendering a source block (tape): the timelines hold */
		bool fade;           /* tape: the block before the landing fades out */
		uint8_t cn;          /* crush: frames the held sample has been held */
		int16_t k;           /* tape: the source frame in hold (ENG_BLOCK: none yet) */
		uint32_t frac;       /* tape: the position's fraction */
		int16_t hold[ENG_BLOCK][2]; /* tape: the last source block; crush: [0] the held one */
		int16_t prev[2];     /* tape: the frame before hold[0]; else the last output frame */
		uint16_t gb[2], ga[2], gl[2]; /* wash: grain delay, age, length (stored samples) */
		float gi[2];         /* wash: 2 / grain length */
		float lp;            /* wash: the feedback's low-pass */
	} brk;
	struct {                 /* the wash's line in granular's window (engine.c) */
		uint16_t w;          /* the write index */
		uint16_t fill;       /* stored samples written since granular last held the window */
	} line;
	uint8_t ptap;            /* triple taps: Play (taps so far) */
	struct {                 /* key routing (cfg.vroute): the live vol key's press in flight */
		uint8_t st;          /* 0 up, 1 down (tap or hold not known yet), 2 held: k sent down */
		uint8_t t, k;        /* the key a tap sends, the key a hold sends (ENG_VDN / ENG_VUP) */
		uint32_t at;         /* the press block */
	} vr;
	uint32_t ptap_at;
	float hbn;               /* the lo-fi tape bed's brown noise state */
	int64_t rejoin;          /* a speed return / reset due at this master frame (prefetch), 0 */

	struct eng_slot slot[ENG_SLOTS];
	struct eng_voice voice[ENG_VOICES];
	uint8_t cache_a[4][ENG_CACHE][512];
	uint8_t cache_b[4][ENG_CACHE_B][512];
	struct eng_ramp master; /* master volume value (gain = v^2) */
	uint8_t mvol;           /* 0..16 */

	/* effects */
	struct eng_inst fx[ENG_FX_N];
	struct fx_filter filt[ENG_SLOTS + 1];
	struct fx_color color[2];
	struct fx_verb verb;
	struct fx_wah wah;
	struct fx_duck duck;
	struct fx_shift shift[2];
	struct fx_grain grain;
	struct fx_bank bank;
	uint8_t gcap;      /* granular capture source: 0 its input, 1-4 slot, 5 master */
	bool gwr;          /* the granular window is written this block */
	struct {
		int8_t slot, v;  /* the repeating slot and voice, -1 = none */
		bool stop;       /* released: fades out, then rejoins its timeline */
		bool half, fin, retrig; /* a stutter (half length), fade-in on, retrigger next */
		uint8_t n, max;  /* repeats so far, cap (0 = until released) */
		int8_t ex;       /* length = beat x 2^ex */
		int64_t la, lz;  /* the window, song frames */
		float g, sp, lpc, lp[2]; /* decay^n, speed step^n, the close low-pass */
	} brp;
	uint8_t fxs;      /* slots rendered into sl[] this block (effects or a send) */
	int8_t dkey;      /* the duck's key slot this block, -1 = none */
	uint32_t fx_seq, cpu_fades;
	uint32_t gdry_at;  /* the CPU guard: its last event (block) */
	uint8_t gdry;      /* events with nothing left to fade in a row (each within GDRY_BLOCKS of the last) */
	uint8_t gcut;      /* slots the guard cut (bits): they return by themselves */
	uint8_t bus_quiet; /* blocks the send bus has been silent (its echo-verb then idles) */
	uint8_t tape_k[3]; /* tape stop knobs: stop time, start time, curve */
	uint32_t rng[ENG_ACTS]; /* chance rolls, one stream per action */
	uint32_t fires, refusals;
	uint32_t spd_forced; /* song speed steps that landed with a stem not read ahead, cut for it (the net: expected 0) */
	float sl[ENG_SLOTS][2][ENG_BLOCK];
	float sb[2][ENG_BLOCK], key[ENG_BLOCK];
	float cy[2][ENG_BLOCK];            /* the wash's bus */
	float cc[2][FX_ALIGN + ENG_BLOCK]; /* a split's clean path, its taps' room before it */
	/* render scratch: a slot's gains, crossfade, fader, key pair; tg, mute (one segment) */
	float rs[7][ENG_BLOCK]; /* the voices' render; after it, a structural fade's copy of the slot's input */
	/* chords */
	struct eng_chord ch;
	struct {             /* Function + Track in a pad mode other than chords */
		int8_t key;      /* the roll pad held + 1, 0 = none */
		int8_t e0;       /* the loop length before it */
		bool fired;      /* its loop started: slip from anchor m on release */
		int64_t m;
		int8_t first;    /* hot cues: the first key of a pair + 1, 0 = none */
		uint32_t at;     /* its press block (m: the grid point its jump counted from) */
		uint8_t thr;     /* punch pads held (bits) */
		uint8_t out;     /* punches that took a macro out, to its depth at the release (bits) */
		uint8_t dep[ENG_SLOTS]; /* a slot's punch depth, of 255: 0 = never set (full) */
	} pad;
	/* The granular mode (cfg.pads ENG_PAD_GRAIN): granular on the master mix, played under
	 * Function. The window keeps rolling (the last 1.02 s of the mix after the cuts) while the
	 * set plays; the macro (fader 2) leaving its bottom latches granular on the master
	 * (admitted like any latch) over the window as it is, and the song plays on under it.
	 * The faders are macros and Track 1-3 held are actions, both the set's (cfg.gmac; the
	 * defaults: playhead, granulate, size + feedback, ring; stutter, ring swell, crush), the
	 * actions on the snap grid as punch pads. Track 4 by the set's granular
	 * hold (cfg.ghold). Hold the song (default): from the next bar line the songs loop
	 * (cfg.gbars: 4, 2 or 1 bars, the master loop) and the window keeps rolling on the loop;
	 * again: the loop lets go at its end and the song carries on. Leave the song: the freeze:
	 * on, the window holds, the stems stop rendering (as cut slots do: the model credits them)
	 * and the song position is marked; off, the song resumes from the marker on the next bar
	 * line, grains off.
	 */
	struct {
		uint8_t v[4];   /* the fader values (ENG_GR_*), of 255 */
		uint8_t act;    /* the actions held (bits) */
		bool in;        /* granular holds the master */
		bool frz;       /* the freeze */
		bool hold;      /* the stems are stopped (the freeze; until the cap has room again) */
		bool lp, rel;   /* hold the song: its loop is queued or on; it lets go at its end */
		uint8_t ref;    /* the macro was refused or taken (bit ENG_GR_MACRO): out until at its bottom */
		uint8_t p[ENG_GP_N]; /* the values now: the defaults, the faders' macros, the actions held */
		uint8_t lat;    /* latched actions on (bits) */
		bool con, cref; /* tape color on the master is the mode's; refused: out until its values are 0 */
		bool von, vref; /* the echo-verb, the same */
		float dr, drt;  /* the drift now and where it heads, -1..1 */
		float lag;      /* the scan: window samples the read point fell behind the playhead */
		bool lback;     /* ... and is on its way back */
		bool layer;     /* the mode's layer is latched: the faders and the Track keys are the
				 * mode's with no Function held (two clean Function taps, the same to
				 * let go; a jam's start lets it go)
				 */
		bool tap2;      /* a clean Function tap, then this press: let go as a tap, the latch; held on, draw */
		bool wait;      /* the map is applied in the next gr_step: an action taken, or a request that
				 * waits for a stem effect it took back to fade out
				 */
		bool bon;       /* the band bank runs on the grains (wet above 0, admitted at ENG_BANK_CY) */
		bool bref;      /* ... was refused: out until its wet has been back at 0 */
		bool bidle;     /* a baked wash's ring with nothing to ring on and its tail over: not run, not counted */
		uint8_t lad;    /* the band bank's shedding ladder: the step it is on (engine.c lad_tab), 0 = all of it */
		uint32_t lad_at; /* the block of its last step down: a step back up waits LAD_BACK after it */
		uint32_t lad_hold; /* the CPU guard took a step: none back above lad_min before this block */
		uint8_t lad_min;
		float bduck;    /* the bank's wet taken down by the ladder: 1 with no band driven, 0 */
		bool lad_wait;  /* lad_fit: no room yet, there is once the bands let go have faded out */
		bool lad_dev;   /* a device of the layer waits for the same: lad_tick asks again */
		uint8_t bkey;   /* the key its bands are on: the lead's key byte, + 0x40 none; 0xFF unset */
		int32_t mark;   /* the freeze's marker: the lead's song frame at its bar line, -1 none */
	} gr;
	/* The baked wash (a granular set, a song with bakes: song.nbake levels of each washed stem,
	 * song.bgrp). A washed stem's bake at a level is one track, its dry share and its wash, and
	 * its slot's voice reads it in the stem's place (voice.bk): the slot's fader, cut, LED,
	 * reverse and half speed are the bake's. The level is picked by the layer's fader 2 (its
	 * bottom: the stems; then level 1 .. N, the one nearest the fader). A move goes to the level
	 * the fader has rested on for BK_GLIDE, a stem at a time in the song's roll order: the
	 * stem's new track is opened in its slot (a second voice, as a switch's), the two crossfade
	 * at equal power once its ring is full, then the next stem: never more than one voice above
	 * the slots'. A voice born meanwhile (a roll, a jump) reads the level its stem is to have.
	 * What reads a bake skips its slot's chain and goes to the wash's bus (cy). The layer's
	 * other faders are devices on the mix after the wash: 1 space (the echo-verb), 3 color (tape
	 * color), 4 ring (the band bank, on the wash's bus only), each an amount of its settings
	 * (cfg.wsc). A device's two scenes are the two halves of that one range: the first from
	 * nothing to half, the second nothing at the fader's bottom, then from just above half to
	 * all of it; the Track key under the fader swaps them at the press.
	 */
	struct {
		int8_t tl;       /* the layer is on: the lead, -1 off */
		int8_t cur, to;  /* the level the stems are at (0: dry), the one a move goes to (-1: none) */
		uint8_t lvl;     /* the level a washed stem's voice is to read (the move's, else cur) */
		uint8_t want;    /* the level under the fader */
		uint8_t st;      /* a move: 0 none, 1 no stem has gone yet (a refusal takes it back), 2 on its way */
		uint8_t kn;      /* the most levels among the songs whose bakes are read (0: none is) */
		bool ref;        /* refused: out until the fader has been back at its bottom */
		bool pick;       /* an entry took the level: the fader takes over when it reaches it */
		bool frz;        /* the freeze: the bakes loop where they were */
		uint8_t v[4];    /* the devices' amounts (their faders by their scenes) and, 1, the wash's fader, of 255 */
		uint8_t sc;      /* devices in their second scene (bit n: fader n's) */
		uint8_t swc;     /* wsc_two: a scene swapped, the device's tail is cut after this block (bits) */
		uint8_t cn;      /* the color's noise, of 255 (by the amount) */
		uint8_t lift;    /* the lift: 1 armed */
		uint8_t fwd;     /* Function + fwd: 1 down, 2 held past a tap (the entry or the freeze fired) */
		uint8_t mom;     /* scene keys down in the layer (bits) */
		bool t2;         /* Track 2 is down in the layer, not yet a hold */
		uint32_t at;     /* the block the fader came to want */
		uint32_t fat;    /* the block the wash's fader last moved (by the pickup, from fref) */
		uint32_t rest;   /* the block the wash's fader last had rested on a level */
		uint16_t fref;
		bool shh;        /* a try after the first refused in a move: its refusal is not shown */
		bool tight;      /* a level had no room for a crossfade: the next is tried on each eighth note */
		uint32_t lift_at; /* the master frame the armed lift fires by itself (2 bars) */
		uint32_t retry;  /* a stem's switch was refused in a move: not again before this block */
		uint32_t rf;     /* ... first at this block (0: none): one refusal is shown, the tries after are not */
		uint32_t pull[4]; /* a waiting fader pulled down: the block of its last step (0: none) */
		uint8_t moved[4]; /* ... the blocks it has now been away from where it was found */
		uint8_t hand[4];  /* ... it moved at a hand's speed this lately: FAD_HAND's blocks left, in twos */
		uint8_t gt[4];    /* a taken fader's amount goes to this, of 255 */
		uint8_t glide;    /* ... on its way there from where it was taken, a bit a fader */
		bool rty;        /* a level was refused for room: asked again, not shown, until it lands */
		uint8_t dip;     /* slots on their way down to the stem in place (bits): cut, switched, back */
		float bw[ENG_SLOTS]; /* each slot's share on the wash's bus at the last block's end */
		uint8_t dir;     /* slots that render straight to the wash's bus this block (bits) */
		uint16_t len;    /* the move's length, blocks (shared out among the washed stems; 0: BK_XF) */
		int32_t fz[ENG_SLOTS]; /* the freeze: where each slot's loop starts, song frames */
	} bk;
	union ch_buf chb;                  /* the chord buffer: shifter line + note windows, or strings */
	struct eng_nwin nw[CH_WINS];
	float csig[ENG_BLOCK];             /* the stem source this block (mono, before gain) */
	int8_t ctap;                       /* the slot tapped into csig this block, -1 */
	uint64_t tinc[ENG_SONGS]; /* the running timelines' steps this segment */
	uint8_t act[ENG_SONGS];
	int seg_s0, seg_i;        /* the segment's first frame, the voice's current one */
	int seg_ah;               /* 1 + the frames a fetch decodes ahead in a segment's voice (0: a block's) */

	/* modulation lanes */
	struct eng_lane lane[ENG_LANES];
	struct eng_fol fol[5];    /* slot 1-4, master */
	uint8_t fmask;            /* the followed sources (bits) */
	float tr_ratio, tr_floor; /* transient: fast > ratio x slow and > floor (sample units) */
	uint32_t set_id;          /* crc32 of the set record, 0 = none */
	struct {                  /* node param bindings this block: instance, knob, offset */
		int8_t id, p;
		float off;
	} lk[ENG_LANES + 3 * ENG_MOVERS + 4]; /* (+ the movers' and the drift's: the space's wet, the color's three amounts) */
	uint8_t nlk;
	struct eng_mover mv[ENG_MOVERS];
	float mv_ring;            /* the movers' and the drift's share of the ring's wet this block, -0.6 .. 0.6 */
	uint8_t mv_dj; /* the slots' DJ filters a filter mover latched (bits): let go with the wash down */
	bool mv_ask;   /* inside movers_set: the stems' movers counted as with the wash up */
	float lmac[ENG_SLOTS];    /* the lanes' offset on each flavor macro this block */
	struct {                  /* the draw context (Function tap, then hold) */
		bool on;
		uint8_t sel;      /* the selected lane */
		uint8_t drawn;    /* lanes the device has drawn (bits) */
		bool edit;        /* this draw changed a lane */
		uint32_t arm;     /* after a clean Function tap: a press until this block enters */
		uint32_t at;      /* entry block (the sweep) */
		uint32_t flash, show_rate, tap_flash;
		uint32_t seq;     /* + 1 when a draw context ends with changes (the app saves) */
		uint32_t tap[5];  /* tap tempo: press blocks, newest last */
		uint8_t ntap;
		struct eng_ramp p[4];
		bool pw[4], pg[4];
		uint64_t pend[4];
		uint16_t pref[4];
	} draw;
	uint32_t tap_bpm;         /* tapped master BPM (Q16.16), 0 = none: over the lead's */
	uint32_t proj;            /* the set's project tempo (Q16.16), 0 = none: over the lead's */
	struct {                  /* the USB-MIDI clock (struct eng_midi) */
		bool on;          /* it holds the master (its commits; a replay's from the log) */
		bool loc;         /* stopped: a Start / Song Position located the songs */
		bool due;         /* ... once the transport's fade is out */
		uint8_t pend;     /* ENG_XP_PLAY / CONT: on the next clock */
		uint8_t nx;       /* the fit's clock count of the next early commit */
		uint16_t spp;     /* the position located (16ths) */
		uint32_t n;       /* clocks in the fit */
		int32_t k;        /* clocks since bar 1 (the DAW's position; < 0 = not anchored) */
		uint32_t seen, at; /* blocks: the last clock, the last commit */
		int64_t x, v;     /* the fit: the last clock's time (Q32.32 output frames), a clock's length */
	} ck;
	float lch[2];             /* the lanes' offsets on the chord level / tone this block */
	float lchg;               /* the chord gain at the last block end (-1 = none yet) */
	bool ltone;               /* a tone lane moved the chord filter: restore it once off */
	struct eng_scene scn;     /* the cued scene (one at a time) */

	/* controls */
	uint16_t keys;
	uint32_t kdown[ENG_KEYS];
	uint8_t ctx;
	uint16_t fpos[ENG_SLOTS];
	uint32_t vpend[2];      /* vol single press waiting for the pair window (block + 1) */
	uint32_t vraw[2];
	bool vswallow, vrep;
	uint32_t vrep_at;
	uint32_t fn_at, stop_at, touched_at;
	bool fn_touched, off_armed;
	bool fn_keyed; /* a key pressed under this Function hold (fn_touched: or a fader moved) */
	uint8_t thawn;          /* faders whose first read since the rail freeze is still due */
	uint8_t thaw_left[ENG_SLOTS]; /* blocks until that read, left under the keys, is taken (0: none) */
	uint32_t play_at;
	uint32_t thaw_at;       /* block + 1 the rail freeze ended */
	struct eng_pend pend[ENG_PEND];
	uint8_t npend;
	struct {                /* the snap-back hold: a Function + Play tap, Function kept down */
		uint32_t at;    /* the tap waits for Function until this block (0: no tap waiting) */
		uint32_t end;   /* held: it lets go by itself at this block */
		uint8_t st;     /* 0 off, 1 held (Function is down, the engine sees it up), 2 let go:
				 * back at the snap point */
		uint8_t cut, rev, half; /* the state at its start, a bit per slot */
		bool loop;      /* the master loop was on (latched) */
		int8_t loop_e;
		uint16_t lp;    /* ... on these timelines */
		uint16_t vol[ENG_SLOTS]; /* the volumes, of 65535 */
		int32_t la[ENG_SONGS];   /* the loop's start on each timeline, song frames */
	} snb;
	struct eng_gl gl;

	/* reads */
	uint8_t rbuf[ENG_READ_MAX][512];
	struct {
		bool busy, done;
		uint8_t voice, n; /* voice RD_HDR: a song header; RD_DROP: voice freed meanwhile */
		uint8_t slot[ENG_READ_MAX];
		int32_t item;     /* the header's set-list item */
	} rd;
	uint32_t capacity;

	/* stats */
	uint32_t underruns, read_errors, reads, nacks, switches;
	uint16_t quiet;   /* blocks of silent output with no input since (mix: stopped and silent, it rests) */
	struct eng_nk nk; /* the last refusal */

	/* LEDs: Track 1-4, Play 1-4 (top to bottom), duty 0..1023 */
	uint16_t led[8];
	uint32_t flash_nack, flash_under, flash_fire, show_vol, show_cue;
};

/* The defaults (snap on, 1/16, 30 ms late window, pickup hint, eng_cycles) for the app to
 * adjust (its tuning record, tune.h).
 */
void eng_cfg_default(struct eng_cfg *c);
void eng_init(struct eng *e, const struct eng_cfg *c, const struct eng_port *p);
/* Load the first song (lead; slots 1-4 stream its stems 1-4). The faders' first reading
 * sets the volumes.
 */
void eng_load(struct eng *e, const struct eng_song *s);
/* The set list (kept by the caller, read-only) and the item eng_load() played. */
void eng_set_list(struct eng *e, const struct eng_item *items, uint16_t n, uint16_t cur);
/* The double flash of all 8 LEDs (a refusal; the app's bad tuning record at boot). Call
 * between blocks.
 */
void eng_nack(struct eng *e);
bool eng_post_input(struct eng *e, struct eng_ev ev);
bool eng_post_io(struct eng *e, struct eng_ev ev);
/* One audio block: ENG_BLOCK interleaved stereo frames. */
void eng_render(struct eng *e, int16_t *out);

/* Effects from outside the flavor macros (the set record and scenes later; the host tests):
 * latch instance id on a target (slot 0-3, ENG_TGT_MASTER, ENG_TGT_SEND), or tgt -1 to let it
 * go (20 ms fade). false = refused: busy on another target, or over the cycle budget (nack).
 * Call between blocks.
 */
bool eng_fx_latch(struct eng *e, int id, int tgt);
/* A knob (0..255) of a latched instance; a latch loads the knobs, so set them after it.
 * false = a filter's dearer mode over the budget (nack).
 */
bool eng_fx_knob(struct eng *e, int id, int p, uint8_t v);
/* A chance action by hand (the rolls fire them by themselves: page 2 f3 / f4 of
 * the beat repeat and granular, on their grid): beat repeat retrigger /
 * stutter on slot n, granular recapture / freeze toggle on target n. false = its effect is not
 * engaged there.
 */
bool eng_fx_fire(struct eng *e, int act, int n);
/* A scene's chain override for slot n (48 B chain record; all zero = the default chain):
 * loaded like a switch's (on-at-start nodes admitted in order, never moving an instance), a
 * structural change through a 20 ms fade of the dirty path. Call between blocks.
 */
void eng_chain_set(struct eng *e, int n, const uint8_t *rec);
/* Cycles per frame: what the latched effects cost (+ limiter, send bus), and what is left
 * for them: the cap (budget_pct of 1,333) less the overhead, the voices by state and their
 * reads' CPU (rd_req_us per request, at most one per audio block, + rd_blk_us per block). Every
 * voice start, un-cut, half speed and latch that would leave fx_cycles > fx_budget is
 * refused with a nack.
 */
int eng_fx_cycles(const struct eng *e);
int eng_fx_budget(const struct eng *e);
/* The rate the mix implies (struct eng hs): 1 = 24 kHz while every voice playing (not a queued
 * switch) is lo-fi and no live input plays (cfg.half), else 0. Admission costs everything that
 * renders at the engine's rate at this rate (each item's cost halved, rounded up, a voice's
 * but for its decode share VDEC; + the upsampler; the chord, the lanes and the limiter stay), so a 48 kHz song or the live input
 * coming in is admitted at the doubled cost of the whole mix.
 */
int eng_hs(const struct eng *e);
/* The app's CPU guard trigger, once a block with the block's cycles: true = post ENG_EV_CPU.
 * Sustained overload only: the mean of the last ENG_GUARD_N blocks over 90 % of a block, then
 * not again for 10 blocks (a fade's time). A single slow block is harmless (the I2S queue
 * holds 4 blocks); 0.16.1 fired on single peaks (1,200-1,500 a frame on eMMC reads) and faded
 * effects the owner engaged.
 */
#define ENG_GUARD_N 8
struct eng_guard {
	uint32_t win[ENG_GUARD_N], sum, n, quiet;
};
bool eng_guard_step(struct eng_guard *g, uint32_t cyc);
/* The app's audio stream ran dry (an I2S write error: a render came late), at now_ms: true =
 * post ENG_EV_CPU. Only the ENG_LATE_N-th late stream within ENG_LATE_MS sheds (then the count
 * starts over); one late block, an eMMC hiccup, sheds nothing.
 */
#define ENG_LATE_N  3
#define ENG_LATE_MS 1000u
struct eng_late {
	uint32_t at[ENG_LATE_N], n;
};
bool eng_late_step(struct eng_late *l, uint32_t now_ms);
/* A mix-in Track n tap with the live entry cued (struct eng_live); false = refused (nack).
 * Call between blocks.
 */
bool eng_live_take(struct eng *e, int n);
/* The USB thread: a MIDI message (0xF8 clock, 0xFA Start, 0xFB Continue, 0xFC Stop; 0xF2 Song
 * Position with pos in 16ths; others ignored) that arrived at counter `now` (struct eng_midi).
 * false = the queue was full (dropped, counted).
 */
bool eng_midi_put(struct eng *e, uint8_t st, uint16_t pos, uint32_t now);

/* A set record's block 0 (NULL or a bad block: the defaults): its settings, then its lanes,
 * admitted in order like latches after the first song is loaded (a refused lane stays off,
 * nack); call between blocks. A DJ binding latches the slot's filter, a send binding the
 * echo-verb on the send bus, a master node binding that effect on the master.
 */
void eng_lanes_set(struct eng *e, const uint8_t *set);
/* The baked wash's layer from a set record's first block (bytes 173-175, 178-191, 479-500). */
void eng_wash_cfg(struct eng_cfg *c, const uint8_t *set);
/* The device draws (points, morph, rate of the lanes drawn) <-> ENG_DRAWS bytes. load: only
 * a record of this set (its id) applies; false = none applied.
 */
void eng_draws_pack(const struct eng *e, uint8_t *buf);
bool eng_draws_load(struct eng *e, const uint8_t *buf, uint32_t len);

/* Jams (the app's eMMC thread; struct eng_jam). get: drain up to max logged bytes (REC,
 * RECEND); put: queue up to n log bytes for the replay (FILL, PLAY); both return the count.
 * end_now: the app is going away while recording (exit, restart, power-off: the audio thread
 * has stopped): the end event goes in, RECEND. take: cue set-list item `item` (a jam) and take
 * it once loaded (the render tools' entry, as a gesture would); armed, it is an overdub. arm:
 * Function + Play tap. An overdub (jam.od) is both: put feeds the source's log, get drains the
 * new one (FILL, PLAY, RECEND), and odblk is the app's 512 B for it: at the take's FILL it
 * holds the new jam's start state, after that the app packs its event blocks there.
 */
uint8_t *eng_jam_odblk(struct eng *e);
uint32_t eng_jam_get(struct eng *e, uint8_t *dst, uint32_t max);
uint32_t eng_jam_put(struct eng *e, const uint8_t *src, uint32_t n);
void eng_jam_end_now(struct eng *e);
bool eng_jam_take(struct eng *e, uint16_t item);
void eng_jam_arm(struct eng *e);
/* The master record's write ring (the app's eMMC thread): blocks ready, the i-th of them (512
 * B; i < avail), and n of them written. Blocks i and i + 1 are adjacent in memory unless i + 1
 * wraps (eng_mrec_run: how many from i are).
 */
uint32_t eng_mrec_avail(const struct eng *e);
uint8_t *eng_mrec_blk(struct eng *e, uint32_t i);
uint32_t eng_mrec_run(const struct eng *e, uint32_t i);
void eng_mrec_done(struct eng *e, uint32_t n);
/* crc16-CCITT (0x1021, init 0xFFFF): checkpoints, event block payloads */
uint16_t eng_crc16(const uint8_t *p, uint32_t n);

int eng_song_parse(const uint8_t *hdr, uint32_t lba, uint32_t blocks, struct eng_song *s);
/* The song speed's steps -3 .. 3 as Q16 ratios (index step + 3), and the six a song can carry
 * baked (a bit of eng_song.spd each).
 */
extern const uint32_t eng_spd_q16[7];
extern const int8_t eng_spd_step[6];
/* Stem i's track at a baked step: its blocks (its stored frames / the ratio, rounded up). */
uint32_t eng_spd_blocks(const struct eng_song *s, int i, int step);
/* A wash track at a baked step: its blocks (the song's frames at the wash's rate / the ratio, rounded up). */
uint32_t eng_spd_wblocks(const struct eng_song *s, int step);
/* The first speed track's block (absolute): after the wash's tracks; no wash: after the stems and the note track. */
uint32_t eng_spd_lba(const struct eng_song *s);
/* A track at a baked step: its first block (absolute), its blocks (0: the song has none). lv 0:
 * stem i's; else the wash's track of level lv for its washed stem i (the i-th of the group).
 */
uint32_t eng_spd_track(const struct eng_song *s, int i, int lv, int step, uint32_t *blocks);
/* Chain record <-> struct. parse: false = not custom (the default chain: c holds its
 * structure, filter > color > granular > space, the rest 0, blend 255, grids 1/16; the
 * engine fills each effect's default params).
 */
bool eng_chain_parse(const uint8_t *rec, struct eng_chain *c);
void eng_chain_pack(const struct eng_chain *c, uint8_t *rec);
uint32_t eng_crc32(const uint8_t *p, uint32_t n);

/* A song's uid is its header's crc32 (bytes 0-507, stored at 508). Before sp-1ll 0.18.0 the uid
 * was the crc32 of the whole block, the CRC residue 0x2144DF1C for every song: a set item, scene
 * slot or jam start state written then still carries it, and matches any song (as it did then).
 */
#define ENG_UID_OLD 0x2144DF1Cu
static inline bool eng_uid_ok(uint32_t uid, const uint8_t *hdr)
{
	return uid == ENG_UID_OLD ||
	       uid == ((uint32_t)hdr[508] | (uint32_t)hdr[509] << 8 | (uint32_t)hdr[510] << 16 |
		       (uint32_t)hdr[511] << 24);
}

/* The master's last step, on a sample of the mix at the master gain (full scale = 1): as it is
 * up to 0.8, bent above toward 1, which it nears and does not reach. No memory: nothing pumps.
 * (Here for the studio's wash audition, render.c, whose sum goes through it as the device's.)
 */
static inline __attribute__((always_inline)) void eng_soft_limit(float *x)
{
	const float t = 0.8f;
	float a = *x < 0.0f ? -*x : *x;

	if (a > t) {
		a = t + (a - t) / (1.0f + (a - t) / (1.0f - t));
		*x = *x < 0.0f ? -a : a;
	}
}

#endif /* SP1LL_ENGINE_H_ */
