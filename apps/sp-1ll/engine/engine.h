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
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_ENGINE_H_
#define SP1LL_ENGINE_H_

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "adpcm.h"

#define ENG_RATE     48000
#define ENG_BLOCK    96            /* frames per audio block: 2 ms */
#define ENG_SLOTS    4
#define ENG_FPB      ADPCM_FRAMES  /* frames per 512 B song block */
#define ENG_CACHE    28            /* blocks per voice: ring 24 + jump 4 */
#define ENG_PATH     24            /* blocks kept ahead on a voice's play path */
#define ENG_READ_MAX 8             /* blocks per read (one CMD18) */
#define ENG_QLEN     64
#define ENG_PEND     16            /* snap queue */
#define ENG_MS(ms)   ((uint32_t)(ms) / 2u) /* ms -> blocks */

enum eng_key { ENG_T1, ENG_T2, ENG_T3, ENG_T4, ENG_PLAY, ENG_RWD, ENG_FWD, ENG_VDN, ENG_VUP,
	       ENG_FN, ENG_KEYS };

enum eng_ev_type {
	ENG_EV_KEY = 1, /* a = enum eng_key, v = 1 down / 0 up */
	ENG_EV_FADER,   /* a = fader 0-3, v = 0..1023 */
	ENG_EV_READ,    /* v = 1 ok / 0 failed: the request in flight is done */
	ENG_EV_RATE,    /* v = measured read rate, blocks/s (admission capacity) */
};

struct eng_ev {
	uint8_t type, a;
	uint16_t v;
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
};

struct eng_cfg {
	uint32_t pair_blocks; /* vol pair window (CONFIG_SPRL_RESTART_PAIR_MS / 2) */
	bool snap_on;         /* defaults: on, 1/16, 30 ms */
	uint8_t snap_grid;
	uint8_t late_ms;
	bool pickup_hint;     /* default on */
	uint32_t speed_q16;   /* bench only: every slot's speed, 65536 = 1.0 (0.5..2.0) */
	uint32_t capacity;    /* read rate (blocks/s) until the port measures one */
};

struct eng_song {
	uint32_t lba, frames, bpm, downbeat; /* bpm Q16.16, 0 = no tempo */
	uint8_t beats_per_bar, tflags;
	struct {
		uint32_t lba, blocks; /* absolute; 0 blocks = no stem */
		float gain;           /* header trim */
	} stem[ENG_SLOTS];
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
	uint8_t blk[ENG_CACHE][512];
	int32_t tag[ENG_CACHE]; /* source block in this slot, -1 = empty */
	uint8_t st[ENG_CACHE];  /* 0 empty, 1 pending, 2 ready */
	int16_t dec[ENG_FPB * 2];
	int32_t dec_id;
	uint32_t lba, blocks;
	float trim;
	int64_t ipos;   /* source frame of h[1] */
	uint32_t frac;  /* Q0.32 between h[1] and h[2] */
	float h[4][2];  /* frames ipos - dir .. ipos + 2 dir */
	int8_t dir;
	bool under;     /* underrun: fading out, waiting for data */
	float uf;       /* underrun fade gain */
	float ufd;
};

struct eng_slot {
	struct eng_ramp vol;  /* fader value 0..1 (gain = v^2) */
	struct eng_ramp mute; /* 1 = audible */
	bool wait;            /* layer switch: hold until the fader moves */
	bool glide;           /* gliding to the next grid point */
	uint64_t glide_end;   /* output frame */
	uint16_t fref;        /* fader position at the layer switch */
	uint16_t ftouch;      /* last position that counted as a touch */
	bool cut, pre, setup;
	bool rev, half, prev, phalf; /* state, and toggles pending for the drop */
	uint32_t tdown;
};

struct eng_pend {
	uint8_t act; /* enum in engine.c */
	int8_t arg;
	int64_t at;  /* master frame it fires on */
	int64_t anchor;
};

struct eng {
	struct eng_port port;
	struct eng_cfg cfg;
	struct eng_song song;
	bool have_song;
	struct eng_q qin, qio;

	uint32_t blk;   /* audio blocks rendered */
	uint64_t T;     /* output frames = blk * ENG_BLOCK */
	int64_t M;      /* master clock, frames, runs while playing */
	uint64_t beat_q, g0_q; /* master beat and grid origin, Q32.32 frames */
	bool started;   /* the master grid origin is set */

	/* transport + timeline */
	bool playing;
	struct eng_ramp tg; /* transport fade */
	int64_t S;      /* timeline (song frame) */
	uint32_t sfrac;
	uint64_t inc_q; /* song frames per output frame, Q32.32 */

	/* master loop */
	bool loop_on, loop_latch, loop_mom;
	int8_t loop_e;  /* length = beat * 2^loop_e */
	int64_t la, lz; /* window [la, lz), song frames */

	struct eng_slot slot[ENG_SLOTS];
	struct eng_voice voice[ENG_SLOTS];
	struct eng_ramp master; /* master volume value (gain = v^2) */
	uint8_t mvol;           /* 0..16 */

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
	uint32_t play_at;
	uint32_t thaw_at;       /* block + 1 the rail freeze ended */
	struct eng_pend pend[ENG_PEND];
	uint8_t npend;

	/* reads */
	uint8_t rbuf[ENG_READ_MAX][512];
	struct {
		bool busy, done;
		uint8_t voice, n;
		uint8_t slot[ENG_READ_MAX];
	} rd;
	uint32_t capacity;

	/* stats */
	uint32_t underruns, read_errors, reads, nacks;

	/* LEDs: Track 1-4, Play 1-4 (top to bottom), duty 0..1023 */
	uint16_t led[8];
	uint32_t flash_nack, flash_under, flash_fire, show_vol;
};

/* The defaults (snap on, 1/16, 30 ms late window, pickup hint) for the app to adjust. */
void eng_cfg_default(struct eng_cfg *c);
void eng_init(struct eng *e, const struct eng_cfg *c, const struct eng_port *p);
/* Load one song (all 4 slots stream its stems). The faders' first reading sets the volumes. */
void eng_load(struct eng *e, const struct eng_song *s);
bool eng_post_input(struct eng *e, struct eng_ev ev);
bool eng_post_io(struct eng *e, struct eng_ev ev);
/* One audio block: ENG_BLOCK interleaved stereo frames. */
void eng_render(struct eng *e, int16_t *out);

int eng_song_parse(const uint8_t *hdr, uint32_t lba, uint32_t blocks, struct eng_song *s);
uint32_t eng_crc32(const uint8_t *p, uint32_t n);

#endif /* SP1LL_ENGINE_H_ */
