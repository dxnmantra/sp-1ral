/*
 * sp-1ll engine core (engine.h): the master beat clock (lead song, tempo glide on a lead
 * change), song timelines, 8 voices streaming IMA-ADPCM from per-voice block
 * caches with an earliest-deadline read scheduler and admission, the 4 slots with their
 * transitions (switch on the bar, equal-power crossfades, mix-in faders with entry pickup by
 * crossing, swap, roll, take all, parked / doubled slots), the set-list cue, brake, echo
 * out, triple taps (whole-mix half / full speed, reset), the master loop (length, loop roll), snap, the home map + held layers (keys in,
 * the vol pair window, cuts / cut sets / 3-key solo, Track setup reverse / half speed,
 * Function + Play hold stop, Function-alone power-off), absolute faders with the layer-switch
 * glide, master volume, soft limiter and the LEDs; the effects' instances, admission and
 * routing, the flavor macros (role defaults, engage / bypass at the bottom zone, stays /
 * the echo-verb) and the beat repeat (a slot's voice looping a window from a grid point).
 *
 * Determinism: inputs are events applied at a block start; time is the block index and the
 * frame counters derived from it; no clock, the effects' RNGs seeded per instance, no libm. Positions and the grid are
 * fixed point (Q32.32), audio is float with the same op order everywhere.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stddef.h>
#include <string.h>
#include "engine.h"

enum { C_HOME, C_FN, C_PLAY, C_TRACK, C_MIX };
enum { A_LOOP = 1, A_LEN, A_LROLL, A_SWITCH, A_BREP, A_ROLL, A_GRAIN, A_CHORD, A_STRUM, A_SCENE,
       A_SPEED, A_RESET, A_HCUE, A_PUNCH, A_BACK, A_GDROP, A_GBACK,
       A_LENH /* A_LEN from the rocker's tap: a shorter loop is the part the song is in */ };
#define BY_CHAIN -2                      /* eng_inst.by: engaged at a chain load */
#define BY_MOVER -3                      /* ... by a filter mover of the wash (mov_filters) */
enum { ST_EMPTY, ST_PEND, ST_READY };
enum { X_NONE, X_AUTO, X_FADER, X_PARK, X_BAKE }; /* who moves a slot's crossfade (X_BAKE: the baked wash, a stem to another level) */
/* roll while the rocker is held / take all; a scene's take all by the set's transition (one
 * slot a bar, as ROLL_TAKE; every slot on the bar; every slot cut on the bar)
 */
enum { ROLL_OFF, ROLL_HOLD, ROLL_TAKE, ROLL_ALL, ROLL_CUT,
       ROLL_SKIP /* take all as a skip: every slot at once, the tempo with them (skip_take) */ };
enum { TAPE_OFF, TAPE_BRAKE, TAPE_START };

#ifdef SP1LL_TAPS
/* The renderer's build only: the mix's running sum copied at each stage (engine.h ENG_TAP_*). */
float eng_tap[ENG_TAPS][2][ENG_BLOCK];
#define TAP(k, l, r, a, b)                                                                         \
	do {                                                                                       \
		memcpy(&eng_tap[k][0][a], &(l)[a], sizeof(float) * (size_t)((b) - (a)));         \
		memcpy(&eng_tap[k][1][a], &(r)[a], sizeof(float) * (size_t)((b) - (a)));         \
	} while (0)
#else
#define TAP(k, l, r, a, b) ((void)0)
#endif

#define TAP_BLOCKS     ENG_MS(250)   /* tap / hold split */
#define STOP_BLOCKS    ENG_MS(1000)  /* Function + Play hold (or the vol pair's): transport stop */
#define FN_TAP_BLOCKS  ENG_MS(500)   /* a clean Function tap (nothing else pressed in it): let go
				      * within this; a hand's press runs over 300 ms. The first
				      * tap of the draw context and both taps of the granular latch
				      */
#define FN_GAP_BLOCKS  ENG_MS(500)   /* ... and the next Function press this soon after it */
#define SPD_TAP_BLOCKS FN_TAP_BLOCKS /* Function + rwd / fwd: a press under this is the song speed's
				       * tap (as long as Function's own); held to it: the brake, the wash's freeze
				       */
#define RK_TAP_BLOCKS  FN_TAP_BLOCKS /* rwd / fwd alone: the cue, the Play loop's length (held on: the mix-in) */
#define TRK_TAP_BLOCKS FN_TAP_BLOCKS /* a Track key: the cut latches (held on: momentary) */
#define SPD_SHOW       ENG_MS(1000)  /* the Play row shows the song speed for this long from a step's landing */
#define JAM_TAP_BLOCKS ENG_MS(500)   /* Function + Play: a Play press under this is the tap (a hand's
				      * are 300 ms and more; from here to the 1 s stop hold: nothing) */
#define SB_BLOCKS      ENG_MS(400)   /* a Function + Play tap, Function still down this long after
				      * Play came up: the snap-back hold (up sooner: the jam tap) */
/* The hold's own limits, each inside one of the kit's dead-man's (which resets the device):
 * SB_IDLE under CONFIG_SPRL_DEADMAN_MS (30 s of Function with no other key pressed: a press
 * restarts it), SB_MAX under CONFIG_SPRL_DEADMAN_MAX_MS (120 s of one Function hold, whatever is
 * pressed). A change to either Kconfig value moves these with it. */
#define SB_IDLE        ENG_MS(25000) /* the hold lets go by itself this long after its last key
				      * press (the Play tap that began it, then any key but Function) */
#define SB_MAX         ENG_MS(100000) /* ... or this long after Function went down */
#define GBACK          ENG_MS(1000)  /* a slot the CPU guard cut is back this long after its last event */
#define SB_WARN        ENG_MS(2000)  /* the Play row blinks this long before either */
#define OFF_ARM_BLOCKS ENG_MS(3000)  /* Function alone, stopped: power-off arms */
#define OFF_BLOCKS     ENG_MS(4000)  /* ... then 1 s animation, release cancels */
#define AUTO_OFF       ENG_MS(600000) /* stopped and untouched 10 min */
#define VREP_FIRST     ENG_MS(500)   /* master volume repeat while held */
#define VREP_EVERY     ENG_MS(120)
#define CUE_SHOW       ENG_MS(1500)
#define GLIDE_FLAT     4800          /* 100 ms, frames */
#define THAW_BLOCKS    ENG_MS(60)    /* a fader's first read this soon after a rail freeze is where
				      * it was left under the keys; past it every read is a move */
#define THAW_SCANS     2             /* that read is taken once it has held still this many scans */
#define THAW_STABLE    (THAW_SCANS * ENG_MS(8) + 2) /* blocks: 8 ms scans, and 2 ms of jitter */
#define THAW_TOL       8             /* of 1023: a next read this close counts as still */
#define THAW_GLIDE     960           /* 20 ms to the fader after a rail freeze, frames */
enum { TH_MOVE, TH_LEFT, TH_TAKE };  /* follow(): a read; left under the keys; taken */
#define HINT_AT        8             /* jump prefetch ranks like a block 8 ahead */
#define HDR_SLACK      (12 * ENG_FPB) /* a header read waits until every ring is this full */
/* Reads go in runs: a request costs as much CPU as a block (~130 + 120 us, SPIM), and a full
 * ring misses one block at a time; it waits for READ_BATCH missing blocks while the first is
 * BATCH_SLACK output frames or more away (a voice 1-4 ring holds 24 blocks, 5-8 16).
 */
#define READ_BATCH     4
#define BATCH_SLACK    (8 * ENG_FPB)
#define DEADBAND       2             /* of 1024 */
/* A fader's read moves less than this by itself (the scan's noise, to be measured on the device):
 * inside it a layer's waiting fader has not moved and the wash's ride is at rest.
 */
#define FAD_NOISE      20            /* of 1024 */
#define MAC_BOTTOM     0.02f         /* flavor macro bottom zone: exactly dry */
#define NOMINAL_BEAT   24000         /* frames: loop / crossfade unit without a tempo */
#define MVOL_STEPS     ENG_MVOL_STEPS
/* a block is decoded as it plays: this many stored frames past the one asked for: a run is
 * what one audio block plays at 1.0x (96 frames, 48 of a lo-fi stem), so every audio block
 * decodes the same share of every stem (with 128, four stems in step decoded 260 frames in
 * two blocks of three and none in the third), never all 505 frames of 4 stems in one block
 */
#define DEC_AHEAD      (ENG_BLOCK - 1)
/* 1 / the samples of this block (a 24 kHz block has half) */
#define INV_NB(e)      ((e)->hs ? 1.0f / (ENG_BLOCK / 2) : 1.0f / ENG_BLOCK)
#ifdef CONFIG_SP1LL_STAGE_PROF
/* ST(k): the time since the last ST (less the brackets inside) to stage k. ST_IN / ST_OUT(k):
 * a bracket, its own time to stage k and taken out of what encloses it.
 */
uint32_t eng_stage[ENG_ST_N], eng_stage_worst[ENG_ST_N], eng_stage_worst_sum;
static uint32_t st_lap, st_nest, st_at[ENG_ST_N];
#define ST_BEGIN() (memcpy(st_at, eng_stage, sizeof(st_at)), st_lap = eng_stage_now(), st_nest = 0)
/* the block's own stages, kept if it is the dearest block since the app cleared the sum */
#define ST_END()                                                      \
	do {                                                          \
		uint32_t sum_ = 0;                                    \
		for (int k_ = 0; k_ < ENG_ST_N; k_++) {               \
			st_at[k_] = eng_stage[k_] - st_at[k_];        \
			sum_ += st_at[k_];                            \
		}                                                     \
		if (sum_ > eng_stage_worst_sum) {                     \
			eng_stage_worst_sum = sum_;                   \
			memcpy(eng_stage_worst, st_at, sizeof(st_at)); \
		}                                                     \
	} while (0)
#define ST(k)                                                 \
	do {                                                  \
		uint32_t t_ = eng_stage_now();                \
		eng_stage[k] += t_ - st_lap - st_nest;        \
		st_lap = t_;                                  \
		st_nest = 0;                                  \
	} while (0)
#define ST_IN() uint32_t st_t0_ = eng_stage_now(), st_n0_ = st_nest
#define ST_OUT(k)                                             \
	do {                                                  \
		uint32_t d_ = eng_stage_now() - st_t0_;       \
		eng_stage[k] += d_ - (st_nest - st_n0_);      \
		st_nest = st_n0_ + d_;                        \
	} while (0)
#else
#define ST_BEGIN() ((void)0)
#define ST_END()   ((void)0)
#define ST(k)      ((void)0)
#define ST_IN()    ((void)0)
#define ST_OUT(k)  ((void)0)
#endif
#ifdef ENG_PROF
uint32_t eng_prof_dec, eng_prof_blk; /* host cycle model: frames decoded, blocks entered */
uint32_t eng_prof_gen;               /* ... samples a voice rendered the general way (one at a time) */
#define PROF_DEC(n) (eng_prof_dec += (uint32_t)(n))
#define PROF_BLK()  (eng_prof_blk++)
#define PROF_GEN()  (eng_prof_gen++)
#else
#define PROF_DEC(n) ((void)(n))
#define PROF_BLK()  ((void)0)
#define PROF_GEN()  ((void)0)
#endif
#define BLK_PER_S_Q16  (95u * 65536u + 3277u) /* 48000 / 505 blocks/s at 1.0x, Q16 */
#define RD_HDR         0xFF
#define RD_DROP        0xFE
#define RD_NTH         0xFD          /* a note track's header block (rd.item = timeline) */
#define RD_NOTE        0xFC          /* a note-track window (rd.slot[0] voice, [1] window) */
#define RD_JAM         0xFB          /* a jam's start state block (a take) */
#define T_GRID         0x01u

#define TRACKS      0x000Fu
#define VOLS        ((1u << ENG_VDN) | (1u << ENG_VUP))
#define ROCKER      ((1u << ENG_RWD) | (1u << ENG_FWD))
#define FREEZE_KEYS (TRACKS | (1u << ENG_PLAY) | VOLS) /* rail sag: faders hold */
#define CTX_KEYS    (TRACKS | (1u << ENG_PLAY) | ROCKER | (1u << ENG_FN))

static void br_wrap(struct eng *e, struct eng_voice *v);
static void br_clear(struct eng *e);
static void cpu_guard(struct eng *e);
static void land_fit(struct eng *e);
static void voice_track(struct eng *e, struct eng_voice *v, int32_t keep);
static bool bk_ride(const struct eng *e);
static bool aligned(const struct eng *e, int n);
static const struct eng_slot *vslot(const struct eng *e, const struct eng_voice *v);
static int cache_slot(const struct eng_voice *v, int32_t b);
static int64_t tl_pos(const struct eng *e, int j, int64_t at);
static int64_t tl_frames(const struct eng_tl *t, int64_t m);
static bool reprime(struct eng *e, struct eng_voice *v, int64_t pos, uint32_t frac);
static void chord_strike(struct eng *e, int deg, int off);
static void hcue_jump(struct eng *e, int k, int64_t late);
static int64_t hcue_frame(const struct eng_song *s, int k);
static void roll_pad_end(struct eng *e);
static void punch(struct eng *e, int n, bool on);
static void punch_key(struct eng *e, int k, bool dn);
static void pad_key(struct eng *e, int k, bool dn);
static void chord_walk(struct eng *e, int dir);
static bool latch(struct eng *e, int id, int tgt, int by, int node);
static void chord_retune(struct eng *e, const uint8_t *old, const int8_t *oh, uint64_t at);
static void chord_strum(struct eng *e, int arg, int off);
static void chord_key(struct eng *e, int k, bool dn);
static bool chord_rocker(struct eng *e, int k, bool dn);
static void chord_fn_up(struct eng *e);
static void chord_vol(struct eng *e, int up, bool dn);
static bool chord_fader(struct eng *e, int n, uint16_t val);
static void chord_pick(struct eng *e, int n, int mode);
static bool note_sched(struct eng *e);
static void note_done(struct eng *e, bool ok);
static bool pending_on(const struct eng *e, uint8_t a, int arg);
/* a gesture loop's controls: slot n's cut, volume, macro and punch; the hot cues; the roll pads */
enum { GL_CUT, GL_VOL = 4, GL_MAC = 8, GL_PUNCH = 12, GL_HCUE = 16, GL_ROLL };
static void gl_put(struct eng *e, int c, unsigned v);
static void gl_key(struct eng *e, bool fwd);
static void gl_drop(struct eng *e);
static void gl_step(struct eng *e);
static void gl_unroll(struct eng *e);
static bool gl_drives(const struct eng *e, int c);
static void ramp_adv(struct eng_ramp *r, uint32_t n);
static void decimate(float *h, const float *x, float *y, int n);
static float knob(const struct eng *e, int id, int p);
static uint64_t lane_per(const struct eng *e, uint8_t rate);
static int lane_cost(const struct eng *e);
static void draw_enter(struct eng *e);
static void draw_leave(struct eng *e);
static void draw_key(struct eng *e, int k);
static void draw_edit(struct eng *e);
static void tap_tempo(struct eng *e, uint32_t raw);
static bool scene_sched(struct eng *e);
static void scene_done(struct eng *e, int32_t i, bool ok);
static void scene_hdr(struct eng *e, int n, bool ok);
static int scene_take(struct eng *e);
static int scene_fits(struct eng *e, int mask);
static void complete(struct eng *e, int n);
static void nk_over(struct eng *e, int over);
static void scene_apply(struct eng *e, int64_t anchor, int off);
static void scene_slot(struct eng *e, int n);
static void scene_fire(struct eng *e, int n);
static bool scene_cued(const struct eng *e);
static bool scene_src(const struct eng *e, int n, int *j, int *k);
static void lane_load(struct eng *e, int i, const uint8_t *r);
static float bk_w(const struct eng *e, const struct eng_slot *s);
static void slot_play(struct eng *e, int n, bool rev, bool half, bool reset);
static void act(struct eng *e, uint8_t a, int8_t arg, int64_t anchor, int off);
static void update_mutes(struct eng *e);
static void loop_off(struct eng *e);
static void drop(struct eng *e, int n);
static int loop_emax(const struct eng *e);
static uint32_t rd32(const uint8_t *p);
static void jam_out(struct eng *e, uint8_t code, const uint8_t *pay, int np);
static void jam_toggle(struct eng *e);
static void sb_restore(struct eng *e);
static bool jam_take(struct eng *e, bool now);
static void mrec_block(struct eng *e, const int16_t *out);
static void mrec_end(struct eng *e);
static void transport(struct eng *e, bool on);
static void wr32(uint8_t *p, uint32_t v);
static void set_lead(struct eng *e, int j, bool glide);
static void retempo(struct eng *e);
static void chain_load(struct eng *e, int n, const uint8_t *rec);
static void jam_pre(struct eng *e);
static void jam_in(struct eng *e, const struct eng_ev *ev);
static void jam_post(struct eng *e);
static void jam_tail(struct eng *e);
static bool jam_rec(const struct eng *e);
static void jam_end(struct eng *e);
static void jam_log(struct eng *e, const struct eng_ev *ev);
static void jam_leds(const struct eng *e, uint16_t *L, int beat, float phase);
static bool jam_lp_voice(const struct eng *e, int n, int64_t *f, int *dir);
static int jam_lp_path(const struct eng *e, int n, int32_t *pb);

/* ---- queues (one producer each) ---- */

static bool q_put(struct eng_q *q, struct eng_ev ev)
{
	unsigned h = atomic_load_explicit(&q->head, memory_order_relaxed);
	unsigned t = atomic_load_explicit(&q->tail, memory_order_acquire);

	if (h - t >= ENG_QLEN) {
		return false;
	}
	q->ev[h % ENG_QLEN] = ev;
	atomic_store_explicit(&q->head, h + 1, memory_order_release);
	return true;
}

static bool q_get(struct eng_q *q, struct eng_ev *ev)
{
	unsigned t = atomic_load_explicit(&q->tail, memory_order_relaxed);
	unsigned h = atomic_load_explicit(&q->head, memory_order_acquire);

	if (t == h) {
		return false;
	}
	*ev = q->ev[t % ENG_QLEN];
	atomic_store_explicit(&q->tail, t + 1, memory_order_release);
	return true;
}

bool eng_post_input(struct eng *e, struct eng_ev ev)
{
	return q_put(&e->qin, ev);
}

bool eng_post_io(struct eng *e, struct eng_ev ev)
{
	return q_put(&e->qio, ev);
}

/* ---- small helpers ---- */

static void ramp_to(struct eng_ramp *r, float tgt, uint32_t len)
{
	r->tgt = tgt;
	r->left = len ? len : 1;
	r->dv = (tgt - r->v) / (float)r->left;
}

/* Use r->v for this sample first, then step: after `len` samples v == tgt exactly. */
static void ramp_step(struct eng_ramp *r)
{
	if (r->left) {
		r->v = --r->left ? r->v + r->dv : r->tgt;
	}
}

/* A sample's step at the engine's rate: 2^hs output frames of the ramp. */
static inline void rstep(const struct eng *e, struct eng_ramp *r)
{
	ramp_step(r);
	if (e->hs) {
		ramp_step(r);
	}
}

static void ramp_hold(struct eng_ramp *r)
{
	r->left = 0;
	r->tgt = r->v;
}

static float clampf(float x, float lo, float hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

/* Equal-power gain sin(x pi / 2), 0..1 -> 0..1 exactly at the ends (Taylor to x^7). */
static float eqp(float x)
{
	if (x <= 0.0f) {
		return 0.0f;
	}
	if (x >= 1.0f) {
		return 1.0f;
	}
	float t = x * 1.5707964f, t2 = t * t;

	/* reciprocals, not divides: per voice and sample in a crossfade */
	return t * (1.0f - t2 * (1.0f / 6.0f) * (1.0f - t2 * (1.0f / 20.0f) * (1.0f - t2 * (1.0f / 42.0f))));
}

static int popcount4(unsigned m)
{
	return (m & 1) + (m >> 1 & 1) + (m >> 2 & 1) + (m >> 3 & 1);
}

static bool down(const struct eng *e, int k)
{
	return e->keys & (1u << k);
}

/* The vol pair is the stop (it decodes, and no key routing drops a vol key): Function + Play
 * held is not. Else Function + Play held is.
 */
static bool pair_stop(const struct eng *e)
{
	return e->cfg.pair && !e->cfg.vroute;
}

static int64_t floordiv(int64_t x, int64_t d)
{
	return x >= 0 ? x / d : -1 - (-x - 1) / d;
}

/* A refusal: the double flash, and which rule it was for the read-out (struct eng_nk). The
 * cycles asked are the refusal's own: an ENG_NK_CPU site calls right after its failed fits(), and
 * an effect that would not latch (ENG_NK_BUSY) was over the cap if its latch left a number (the
 * paths to a latch clear the last one first: latch, eng_fx_latch, gm_fx, lane_latch).
 */
static void nack_(struct eng *e, int why, int line)
{
	if (e->bk.shh || e->roll_shh) { /* a washed stem's move, a roll's step tried again: shown once */
		return;
	}
	why = why == ENG_NK_BUSY && e->nk.over ? ENG_NK_CPU : why;
	e->nk.line = (uint16_t)line;
	e->nk.why = (uint16_t)why;
	e->nk.wash = e->bk.st;
	e->nk.ask = why == ENG_NK_CPU ? e->nk.over : 0;
	e->nk.over = 0;
	e->nacks++;
	e->flash_nack = e->blk + ENG_MS(320);
	jam_out(e, ENG_JE_NACK, NULL, 0); /* an outcome: the jam's timeline marks it */
}

#define nack(e, why) nack_(e, why, __LINE__)

void eng_nack(struct eng *e)
{
	nack(e, ENG_NK_APP);
}

/* ---- tempo, grid, snap ---- */

/* Beat in output frames, Q32.32, at bpm (Q16.16); 0 = no tempo. */
static uint64_t beat_of(uint32_t bpm)
{
	if (!bpm) {
		return 0;
	}
	uint64_t n = (uint64_t)2880000u << 32; /* 60 s x 48 kHz, x 2^16 for bpm Q16.16 */
	uint64_t q1 = n / bpm, q2 = ((n % bpm) << 16) / bpm;

	return q1 << 16 | (q2 & 0xFFFFu);
}

/* The song speed's steps (Function + rwd / fwd), Q16: a fourth, a fifth and an octave down and
 * up; step 0 is the song as it is (x 1, exactly).
 */
#define SPD_N 3
#define spd_tab eng_spd_q16

static uint32_t spd_mul(const struct eng *e, uint32_t x)
{
	return e->spd_i ? (uint32_t)((uint64_t)x * spd_tab[e->spd_i + SPD_N] >> 16) : x;
}

/* Song frames per output frame (Q32.32): gridded songs follow the master tempo, others
 * play at their native tempo; x the bench speed either way (in the master BPM).
 */
static uint64_t ratio_at(const struct eng *e, const struct eng_song *s, uint32_t bpm, int step)
{
	if (bpm && s->bpm && (s->tflags & T_GRID)) { /* (a baked step's track: the song at that step's tempo) */
		return ((uint64_t)bpm << 32) / (uint32_t)((uint64_t)s->bpm * spd_tab[step + SPD_N] >> 16);
	}
	return (uint64_t)spd_mul(e, e->cfg.speed_q16) << 16;
}

/* The baked step timeline t's stems are read at where the song speed asked lands: the speed's
 * own, where the song follows the tempo and carries its stems at it; 0: the song's own stems,
 * resampled.
 */
static int tl_bake(const struct eng *e, const struct eng_tl *t)
{
	const struct eng_song *s = &t->song;

	if (!e->spd_i || !s->bpm || !(s->tflags & T_GRID)) {
		return 0;
	}
	for (int k = 0; k < 6; k++) {
		if (eng_spd_step[k] == e->spd_i && s->spd >> k & 1u) {
			return e->spd_i;
		}
	}
	return 0;
}

/* Song j's ratio as the model counts it: as it is, or (e->land) where a tempo step on its way
 * lands. The songs keep the old tempo until the step's beat point, so what is asked in the wait
 * is counted at both (cy_over, admit): it must still fit when the step lands.
 */
static uint64_t inc_cnt(const struct eng *e, int j)
{
	const struct eng_tl *t = &e->tl[j];

	return e->land ? ratio_at(e, &t->song, e->bpm_tgt, e->spd_turn ? tl_bake(e, t) : t->bstep) : t->inc_q;
}

/* The songs' ratios at the tempo: as their tracks are, or (asked) as where a song speed lands. */
static void retempo_as(struct eng *e, bool asked)
{
	e->beat_q = beat_of(e->bpm);
	for (int j = 0; j < ENG_SONGS; j++) {
		struct eng_tl *t = &e->tl[j];

		if (t->used) {
			t->inc_q = ratio_at(e, &t->song, e->bpm, asked ? tl_bake(e, t) : t->bstep);
		}
	}
}

static void retempo(struct eng *e)
{
	retempo_as(e, false);
}

/* p (Q32.32) x a / b, rounded down. */
static int64_t q_scale(int64_t p, uint32_t a, uint32_t b)
{
	int64_t hi = (p >> 32) * a, q = floordiv(hi, b);
	uint64_t lo = ((uint64_t)(hi - q * b) << 32) + (uint64_t)(uint32_t)p * a;

	return (int64_t)((uint64_t)q << 32) + (int64_t)(lo / b);
}

/* A timeline counts its track's frames (eng_tl.bstep): song frame f there, and back; its end. */
static int64_t tl_in(const struct eng_tl *t, int64_t f)
{
	return t->bstep ? q_scale((int64_t)((uint64_t)f << 32), 65536u, spd_tab[t->bstep + SPD_N]) >> 32 : f;
}

static int64_t tl_out(const struct eng_tl *t, int64_t f)
{
	return t->bstep ? q_scale((int64_t)((uint64_t)f << 32), spd_tab[t->bstep + SPD_N], 65536u) >> 32 : f;
}

/* ... and its voices play whole frames of that track (no interpolation at the track's own
 * tempo: x 1's cost), the timeline's fraction of a frame behind it.
 */
static uint32_t tl_frac(const struct eng_tl *t)
{
	return t->bstep ? 0 : t->sfrac;
}

static int64_t tl_end(const struct eng_tl *t)
{
	uint32_t q = spd_tab[t->bstep + SPD_N];

	return t->bstep ? (int64_t)(((uint64_t)t->song.frames * 65536u + q - 1) / q) : (int64_t)t->song.frames;
}

static uint64_t beat_or_nominal(const struct eng *e)
{
	return e->beat_q ? e->beat_q : (uint64_t)NOMINAL_BEAT << 32;
}

/* Grid step (Q32.32 master frames) of division g, from a beat. */
static uint64_t div_step(uint64_t beat, int g)
{
	static const uint8_t num[ENG_GRIDS] = {1, 1, 1, 1, 2, 1, 1, 1};
	static const uint8_t den[ENG_GRIDS] = {1, 2, 4, 8, 3, 3, 6, 12};

	return beat / den[g] * num[g];
}

/* Snap grid for trigger actions: 0 = act at the press (snap off, or no tempo). */
static uint64_t snap_step(const struct eng *e)
{
	return e->cfg.snap_on && e->beat_q ? div_step(e->beat_q, e->cfg.snap_grid) : 0;
}

/* Fire point (master frame) of an action pressed at master frame raw on a grid of step st
 * from origin org (Q32.32), its odd points sw later (swing); *anchor = the grid point it counts
 * as. A press within the late window (min(late, half a step)) after a point fires at once.
 * Loose snap: so does a press within the same window before a point (it counts as the press:
 * a pushed strike stays where the hand put it).
 */
static int64_t snap_to(const struct eng *e, int64_t raw, int64_t org, uint64_t st, int64_t sw,
		       int64_t *anchor)
{
	if (!st) {
		*anchor = raw;
		return raw;
	}
	int64_t w = e->cfg.snap_on ? (int64_t)e->cfg.late_ms * 48 : 0;
	int64_t half = (int64_t)(st >> 33), lim = w < half ? w : half;
	int64_t rq = (int64_t)((uint64_t)raw << 32);
	int64_t k = floordiv(rq - org, (int64_t)st);

	if ((k & 1) && rq < org + k * (int64_t)st + sw) {
		k--; /* before the swung point: after the point before it */
	}
	int64_t gp = (org + k * (int64_t)st + (k & 1 ? sw : 0)) >> 32;
	int64_t np = (org + (k + 1) * (int64_t)st + (k & 1 ? 0 : sw)) >> 32;

	if (raw - gp <= lim) {
		*anchor = gp;
		return raw;
	}
	if (e->cfg.snap_on == ENG_SNAP_LOOSE && np - raw <= lim) {
		*anchor = raw;
		return raw;
	}
	*anchor = np;
	return np;
}

/* The snap grid; a 1/16 grid's off points (from the beat) swing cfg.swing twelfths of a step. */
static int64_t snap(const struct eng *e, int64_t raw, int64_t *anchor)
{
	uint64_t st = snap_step(e);

	return snap_to(e, raw, e->g0_q, st,
		       e->cfg.snap_grid == ENG_G16 ? (int64_t)(st / 12) * e->cfg.swing : 0, anchor);
}

/* Bar grid: a bar point as origin, and the bar step. */
static int64_t bar_org(const struct eng *e)
{
	return e->g0_q - (int64_t)e->g0_k * (int64_t)e->beat_q;
}

static uint64_t bar_q(const struct eng *e)
{
	return e->beat_q * e->bpb;
}

/* The last bar line at or before master frame m (m itself without a tempo). */
static int64_t bar_at(const struct eng *e, int64_t m)
{
	if (!e->beat_q || !e->started) {
		return m;
	}
	int64_t org = bar_org(e), st = (int64_t)bar_q(e);

	return (org + floordiv((int64_t)((uint64_t)m << 32) - org, st) * st) >> 32;
}

/* The first bar (or beat) point after master frame m. */
static int64_t next_point(const struct eng *e, int64_t m, bool bar)
{
	int64_t org = bar ? bar_org(e) : e->g0_q, st = (int64_t)(bar ? bar_q(e) : e->beat_q);
	int64_t k = floordiv((int64_t)((uint64_t)m << 32) - org, st) + 1;
	int64_t p = (org + k * st) >> 32;

	return p > m ? p : (org + (k + 1) * st) >> 32;
}

/* Move the grid origin to the last beat point before M. */
static void grid_rebase(struct eng *e)
{
	if (!e->beat_q) {
		return;
	}
	int64_t k = floordiv((int64_t)((uint64_t)e->M << 32) - e->g0_q - 1, (int64_t)e->beat_q);

	e->g0_q += k * (int64_t)e->beat_q;
	e->g0_k = (uint8_t)(((int64_t)e->g0_k + k % e->bpb + e->bpb) % e->bpb);
}

/* d (Q32.32 master frames) at the tempo that was, at the tempo now: as many beats. */
static int64_t tempo_scale(const struct eng *e, int64_t d, uint32_t was)
{
	uint64_t q = (uint64_t)(d >> 24) * was; /* d x was / e->bpm in 64 bits */

	return (int64_t)((q / e->bpm << 24) + ((q % e->bpm << 24) + (uint64_t)(d & 0xFFFFFF) * was) / e->bpm);
}

/* The tempo changed at pivot (Q32.32): master frame m after it, as many beats after it as before. */
static int64_t retime(const struct eng *e, int64_t m, int64_t pivot, uint32_t was)
{
	int64_t d = (int64_t)((uint64_t)m << 32) - pivot;

	return d > 0 ? (pivot + tempo_scale(e, d, was)) >> 32 : m;
}

/* ... so what waits for a grid point still fires on it: the queued actions, the voices held for
 * them, a speed return's point, an armed jam's bar, the lift's two bars, an arp's next note;
 * and a held roll pad's start, which its release counts the songs' way from.
 */
static void grid_moved(struct eng *e, int64_t pivot, uint32_t was)
{
	if (!was || !e->bpm || was == e->bpm) {
		return;
	}
	for (int i = 0; i < e->npend; i++) {
		e->pend[i].at = retime(e, e->pend[i].at, pivot, was);
		e->pend[i].anchor = retime(e, e->pend[i].anchor, pivot, was);
	}
	for (int i = 0; i < ENG_VOICES; i++) {
		if (e->voice[i].tl >= 0 && e->voice[i].hold) {
			e->voice[i].start = retime(e, e->voice[i].start, pivot, was);
		}
	}
	if (e->ch.arp && e->ch.amaster) {
		e->ch.anext = retime(e, e->ch.anext, pivot, was);
	}
	e->rejoin = e->rejoin ? retime(e, e->rejoin, pivot, was) : 0;
	if ((e->jam.mode == ENG_JAM_ARMED || e->jam.want == 2) && e->jam.bar != INT64_MIN) {
		e->jam.bar = retime(e, e->jam.bar, pivot, was);
	}
	if (e->pad.key && e->pad.fired) { /* a roll pad's slip: the songs' way since, as long at this tempo */
		e->pad.m = (pivot - tempo_scale(e, pivot - (int64_t)((uint64_t)e->pad.m << 32), was)) >> 32;
	}
	if (e->bk.lift) {
		e->bk.lift_at = (uint32_t)retime(e, e->M + (int32_t)(e->bk.lift_at - (uint32_t)e->M), pivot, was);
	}
}

/* The master clock is set back by d frames (a replayed jam's loop point): what waits for a grid
 * point waits as long as it did.
 */
static void grid_back(struct eng *e, int64_t d)
{
	for (int i = 0; i < e->npend; i++) {
		e->pend[i].at -= d;
		e->pend[i].anchor -= d;
	}
	for (int i = 0; i < ENG_VOICES; i++) {
		if (e->voice[i].tl >= 0 && e->voice[i].hold) {
			e->voice[i].start -= d;
		}
	}
	if (e->ch.arp && e->ch.amaster) {
		e->ch.anext -= d;
	}
	e->rejoin = e->rejoin ? e->rejoin - d : 0;
	if (e->pad.key && e->pad.fired) {
		e->pad.m -= d;
	}
	e->bk.lift_at -= (uint32_t)d;
}

#define BK_FROZEN 0x80u /* voice.bk: in the freeze's loop */
#define BK_FZ    12           /* the freeze's loop, stored blocks (252 ms at 24 kHz), played there and back */

/* A voice in its reversed slot's loop (struct eng_voice rl). */
static inline bool rev_on(const struct eng_voice *v)
{
	return v->rl && !(v->bk & BK_FROZEN); /* (the freeze's loop turns around by itself) */
}

/* A reversed loop's length, track frames Q32.32 (kept to 1/65536 of a frame). */
static inline uint64_t rev_q(const struct eng_voice *v)
{
	return (uint64_t)v->rl << 32 | (uint32_t)v->rq << 16;
}

static inline void rev_set(struct eng_voice *v, uint64_t len)
{
	v->rl = (uint32_t)(len >> 32);
	v->rq = (uint16_t)(len >> 16);
}

/* The first block of stem k's track: the stem (lv 0) or its wash's level lv, at a baked speed's
 * step (0: the song's own, x 1).
 */
static uint32_t track_at(const struct eng_song *s, int k, int lv, int step)
{
	int w = __builtin_popcount(s->bgrp & ((1u << k) - 1u));
	uint32_t nb;

	if (step) {
		return eng_spd_track(s, lv ? w : k, lv, step, &nb);
	}
	return lv ? s->bake + (uint32_t)(w * s->nbake + lv - 1) * s->blen : s->stem[k].lba;
}

#define SPD_AHEAD 8 /* blocks of the new track read ahead: the 4 beside the ring and 4 of the ring's last */
#define SPD_LEAD 8 /* frames: those before a place that its interpolator reads, and the rounding */

/* Voice n's song goes to another speed's tracks on the next beat (a song speed's step on its
 * way): the voice's place there, a frame of the new track, and that track as blocks from the
 * one it reads now (the cache's tags). The blocks from there are read ahead of the beat beside
 * the path (hint) and kept through the turn, so the voice plays on with no gap.
 */
/* A voice whose place on a beat to come is known: on its timeline, or its slot at half speed or
 * reversed (off the timeline, on from where it is the way it goes, at the song's rate or half).
 */
static bool spd_known(const struct eng *e, int n)
{
	const struct eng_voice *v = &e->voice[n];

	return aligned(e, n) || (!v->det && !v->br && !v->hold);
}

static bool spd_ahead(const struct eng *e, int n, int64_t *f, int32_t *off)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = v->tl >= 0 ? &e->tl[v->tl] : NULL;
	int to = t ? tl_bake(e, t) : 0;
	int64_t beat = (e->g0_q + (int64_t)e->beat_q) >> 32;

	if (!e->spd_turn || e->bpm_steps != 1 || !t || to == t->bstep || v->bk & BK_FROZEN || !spd_known(e, n) || !v->frames) {
		return false; /* (no frames: a song's empty stem, nothing to read) */
	}
	bool al = aligned(e, n) || e->rst; /* (the reset with it: every slot back on the timeline there) */
	int dir = al ? 1 : v->dir;
	int64_t on = tl_frames(t, beat > e->M ? beat - e->M : 0) >> vslot(e, v)->half;
	int64_t p = al ? tl_pos(e, v->tl, beat) : v->ipos + dir * on;
	bool lp = al && e->loop_on && t->lp && t->lz > t->la && p >= t->la;

	if (!al && dir < 0 && rev_on(v) && p <= v->ra) {
		p += (int64_t)v->rl; /* a reversed slot's loop: past its start by then, on from its end */
	}

	if (lp && p >= t->lz) {
		p = t->la + (p - t->la) % (t->lz - t->la); /* inside the loop */
	}
	/* (the turn is made at the start of the beat's block: up to a block before the beat) */
	p -= dir * tl_frames(t, ENG_BLOCK);
	p += lp && p < t->la ? t->lz - t->la : 0; /* ... a beat on the loop's start: before its end */
	p = p > 0 ? p : 0;
	*f = q_scale((int64_t)((uint64_t)p << 32), spd_tab[t->bstep + SPD_N], spd_tab[to + SPD_N]) >> 32;
	*f = dir < 0 ? *f + SPD_LEAD : *f > SPD_LEAD ? *f - SPD_LEAD : 0;
	*off = (int32_t)(track_at(&t->song, v->stem, v->bk, to) - v->lba);
	return true;
}

/* ... the new track's block the voice plays k blocks on from frame f there: on through a loop's
 * end to its start, as its path will go (a loop shorter than what is read ahead wraps inside it).
 */
static int32_t spd_blk(const struct eng *e, const struct eng_voice *v, int64_t f, int k)
{
	const struct eng_tl *t = &e->tl[v->tl];
	uint32_t a = spd_tab[t->bstep + SPD_N], b = spd_tab[tl_bake(e, t) + SPD_N];
	int64_t fpb = (int64_t)ENG_FPB << v->sh;
	int64_t la = q_scale((int64_t)((uint64_t)t->la << 32), a, b) >> 32;
	int64_t lz = q_scale((int64_t)((uint64_t)t->lz << 32), a, b) >> 32;
	int32_t blk = (int32_t)(f / fpb);

	int dir = e->rst ? 1 : v->dir;
	bool rv = dir < 0 && rev_on(v);
	int64_t ra = rv ? q_scale((int64_t)((uint64_t)v->ra << 32), a, b) >> 32 : 0;
	int64_t rz = rv ? ra + (q_scale((int64_t)rev_q(v), a, b) >> 32) + 2 : 0;

	while (k--) {
		if (rv && blk <= (int32_t)((ra > 1 ? ra - 1 : 0) / fpb)) {
			blk = (int32_t)(rz / fpb); /* a reversed slot's loop: from its start to its end, as its path goes */
			continue;
		}
		blk += dir; /* (reversed: the blocks before) */
		if (dir > 0 && !e->rst && e->loop_on && t->lp && f < lz && blk * fpb >= lz + 2) { /* (the reset: the loop off, on past its end) */
			blk = (int32_t)(la / fpb);
		}
	}
	/* (the new track's last block at most: a step in the song's last seconds reads no further) */
	int32_t last = (int32_t)(((int64_t)(((uint64_t)t->song.frames * 65536u + b - 1) / b) - 1) / fpb);

	return blk < 0 ? 0 : blk > last ? last : blk;
}

/* ... its blocks there are read: the turn can be made without a cut. */
static bool spd_ready(const struct eng *e, int n)
{
	const struct eng_voice *v = &e->voice[n];
	int64_t f;
	int32_t off;

	if (!spd_ahead(e, n, &f, &off)) {
		return false;
	}
	for (int k = 0; k < SPD_AHEAD; k++) {
		int c = cache_slot(v, spd_blk(e, v, f, k) + off);

		if (c < 0 || v->st[c] != ST_READY) {
			return false;
		}
	}
	return true;
}

/* A song speed's step lands: every song goes to the tracks it has for that speed (tl_bake), in
 * place, as a wash's level without room does: its timeline counts the new track's frames from
 * where it stands (the same place of the song: S, the loop, a snap-back's and a freeze's mark, a
 * beat repeat's window), its voices read the new track from there and are silent until their
 * rings are full. So a baked speed costs what x 1 costs, and what a song has no tracks for is
 * resampled as before.
 */
static void spd_turn(struct eng *e, int j, int to)
{
	struct eng_tl *t = &e->tl[j];
	uint32_t a = spd_tab[t->bstep + SPD_N], b = spd_tab[to + SPD_N];
	int64_t p = q_scale((int64_t)((uint64_t)t->S << 32) + t->sfrac, a, b);

	t->S = p >> 32;
	t->sfrac = (uint32_t)p;
	t->la = q_scale((int64_t)((uint64_t)t->la << 32), a, b) >> 32;
	t->lz = q_scale((int64_t)((uint64_t)t->lz << 32), a, b) >> 32;
	e->snb.la[j] = (int32_t)(q_scale((int64_t)((uint64_t)e->snb.la[j] << 32), a, b) >> 32);
	if (j == e->lead && e->gr.mark >= 0) {
		e->gr.mark = (int32_t)(q_scale((int64_t)((uint64_t)e->gr.mark << 32), a, b) >> 32);
	}
	if (e->brp.v >= 0 && e->voice[e->brp.v].tl == j) {
		e->brp.la = q_scale((int64_t)((uint64_t)e->brp.la << 32), a, b) >> 32;
		e->brp.lz = q_scale((int64_t)((uint64_t)e->brp.lz << 32), a, b) >> 32;
	}
	t->bstep = (int8_t)to;
	for (int i = 0; i < ENG_VOICES; i++) {
		struct eng_voice *v = &e->voice[i];

		if (v->tl != j || v->bk & BK_FROZEN) {
			continue; /* (the freeze's loop stays on the track it was made on: frz_off) */
		}
		/* the new track as blocks from the old one: what was read ahead of the turn (spd_ahead) */
		int32_t keep = spd_known(e, i) ? (int32_t)(track_at(&t->song, v->stem, v->bk, to) - v->lba) : 0;

		if (v->rl) { /* a reversed slot's loop: the same place of the song */
			v->ra = (int32_t)(q_scale((int64_t)((uint64_t)v->ra << 32), a, b) >> 32);
			rev_set(v, (uint64_t)q_scale((int64_t)rev_q(v), a, b));
		}
		p = q_scale((int64_t)((uint64_t)v->ipos << 32) + (int64_t)v->frac * v->dir, a, b);
		v->ipos = v->dir > 0 ? p >> 32 : -((-p) >> 32);
		v->frac = to ? 0 : (uint32_t)((p - (int64_t)((uint64_t)v->ipos << 32)) * v->dir);
		if (aligned(e, i) && !v->hold) {
			v->ipos = t->S; /* on the timeline: its place, so the frame's part a baked track drops is not lost a turn */
			v->frac = to ? 0 : t->sfrac;
		}
		voice_track(e, v, keep);
		if (keep && reprime(e, v, v->ipos, v->frac)) { /* read ahead: it plays on */
			v->fill = false;
			v->uf = 1.0f;
			v->ufd = 0.0f;
		} else {
			v->uf = 0.0f;
		}
	}
}

/* A voice leaves the freeze's loop for its song, in place: on the track of the step the song
 * has come to meanwhile.
 */
static void frz_off(struct eng *e, struct eng_voice *v)
{
	const struct eng_tl *t = &e->tl[v->tl];

	v->bk &= (uint8_t)~BK_FROZEN;
	if (v->lba != track_at(&t->song, v->stem, v->bk, t->bstep)) {
		voice_track(e, v, 0);
	}
}

static void spd_land(struct eng *e)
{
	for (int j = 0; e->spd_turn && j < ENG_SONGS; j++) {
		if (e->tl[j].used && tl_bake(e, &e->tl[j]) != e->tl[j].bstep) {
			spd_turn(e, j, tl_bake(e, &e->tl[j]));
		}
	}
	e->spd_show = e->spd_turn ? SPD_SHOW : e->spd_show;
	e->spd_turn = false;
}

/* The slots whose songs go to other tracks where the song speed on its way lands: true while
 * the step cannot land (a voice's new track is not read ahead yet, or a slot that cannot be read
 * ahead is not cut: the step then waits for the next beat). cut: with every voice that can be
 * read ahead ready, the slots that cannot (their place on the beat not known: in a beat repeat) are cut
 * now, a block's ramp, as a Track key cuts, and silent until their rings are full on the new
 * track; with one not ready nothing is cut, the step will wait.
 */
#define SPD_NET 4 /* beats: a step that still waits then lands all the same, what is not read cut as a reversed slot was */

static bool spd_cut(struct eng *e, bool cut)
{
	unsigned blind = 0, late = 0;
	bool wait = false, net = cut && e->spd_beats >= SPD_NET - 1 && e->tape == TAPE_OFF;

	for (int n = 0; e->spd_turn && n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		int j = s->va >= 0 ? e->voice[s->va].tl : -1;
		int64_t f;
		int32_t off;

		if (j < 0 || tl_bake(e, &e->tl[j]) == e->tl[j].bstep || e->spd_dip >> n & 1u || e->voice[s->va].bk & BK_FROZEN ||
		    !e->voice[s->va].frames) {
			continue; /* (the freeze's loop is not turned; an empty stem has nothing to cut) */
		}
		wait |= e->tape != TAPE_OFF; /* a brake, a tape start: the step lands after it, read ahead */
		if (!spd_ahead(e, s->va, &f, &off) || (s->vb >= 0 && !spd_ahead(e, s->vb, &f, &off))) {
			blind |= 1u << n;
		} else if (!spd_ready(e, s->va) || (s->vb >= 0 && !spd_ready(e, s->vb))) {
			late |= 1u << n;
		}
	}
	if (net && late) { /* (counted: the device's console line shows if it ever happens) */
		blind |= late;
		late = 0;
		e->spd_forced++;
	}
	wait |= late != 0;
	for (int n = 0; cut && !wait && n < ENG_SLOTS; n++) {
		if (blind >> n & 1u) {
			e->spd_dip |= (uint8_t)(1u << n);
			ramp_to(&e->slot[n].mute, 0.0f, ENG_BLOCK);
		}
	}
	return wait || (blind && !cut);
}

/* ... and back, a slot when its voices' rings are full on the new track. */
static void spd_dips(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS && !(e->spd_turn && e->bpm_steps == 1); n++) {
		struct eng_slot *s = &e->slot[n];

		if (!(e->spd_dip >> n & 1u) || (s->va >= 0 && e->voice[s->va].under) || (s->vb >= 0 && e->voice[s->vb].under)) {
			continue;
		}
		e->spd_dip &= (uint8_t)~(1u << n);
		if (!s->cut && !s->setup && !e->gr.hold && !(e->bk.dip >> n & 1u)) {
			ramp_to(&s->mute, 1.0f, ENG_BLOCK);
		}
	}
}

/* Lead change glide: one BPM step on every beat point, the grid re-anchored on it. */
static void tempo_step(struct eng *e)
{
	spd_dips(e);
	if (!e->bpm_steps || !e->playing || !e->beat_q) {
		if (e->rst) { /* its step is gone (stopped, a tapped tempo): the reset now */
			e->rst = false;
			act(e, A_RESET, 0, e->M, 0);
		}
		return;
	}
	grid_rebase(e);
	int64_t next = e->g0_q + (int64_t)e->beat_q;

	e->rejoin = e->rst ? next >> 32 : e->rejoin;

	if (next >= (int64_t)((uint64_t)(e->M + ENG_BLOCK) << 32)) { /* no beat point in this block */
		if (e->bpm_steps == 1 && next < (int64_t)((uint64_t)(e->M + 2 * ENG_BLOCK) << 32)) {
			(void)spd_cut(e, true); /* in the next one: what is not read ahead is silent by then */
		}
		return;
	}
	if (e->bpm_steps == 1 && (e->tape != TAPE_OFF || spd_cut(e, false))) {
		e->spd_beats += e->tape == TAPE_OFF && e->spd_beats < 255;
		return; /* in a brake or its tape start (a resampled step too), the new tracks not read yet, or no time for a cut: the next beat */
	}
	e->g0_q += (int64_t)e->beat_q;
	e->g0_k = (uint8_t)((e->g0_k + 1) % e->bpb);
	uint32_t was = e->bpm;

	e->bpm = (uint32_t)((int64_t)e->bpm + ((int64_t)e->bpm_tgt - (int64_t)e->bpm) / e->bpm_steps);
	if (--e->bpm_steps == 0) {
		e->bpm = e->bpm_tgt;
		e->spd_beats = 0;
		spd_land(e);
		if (e->rst) { /* the reset with it: the slots back on the timeline, on the tracks read ahead there */
			e->rst = false;
			act(e, A_RESET, 0, e->M, 0);
		}
	}
	retempo(e);
	grid_moved(e, e->g0_q, was);
	if (!e->bpm_steps) {
		land_fit(e);
	}
}

static void set_lead(struct eng *e, int j, bool glide)
{
	const struct eng_song *s = &e->tl[j].song;
	uint32_t want = (uint32_t)((uint64_t)(e->proj ? e->proj : s->bpm) * e->cfg.speed_q16 >> 16);

	want = e->tap_bpm && want ? e->tap_bpm : want; /* a tapped, a project tempo hold over it */
	e->spd_base = want;
	want = spd_mul(e, want); /* the song speed's step holds over a lead change */
	e->lead = (int8_t)j;
	if (want && glide && e->bpm && e->playing && e->started) {
		grid_rebase(e);
		e->bpb = s->beats_per_bar;
		e->g0_k %= e->bpb;
		e->bpm_tgt = want;
		e->bpm_steps = (uint8_t)(2 * e->bpb); /* over 2 bars */
		return;
	}
	e->bpb = s->beats_per_bar;
	e->g0_k %= e->bpb;
	if (!want) {
		return; /* no tempo: the master keeps its own */
	}
	e->bpm = want;
	e->bpm_steps = 0;
	retempo(e);
}

/* End (output frame) of a layer-switch glide whose first move lands at this block. */
static uint64_t glide_end(const struct eng *e)
{
	uint64_t t0 = e->T;

	if (!e->beat_q || !e->playing) {
		return t0 + GLIDE_FLAT; /* no tempo (or no running clock): 100 ms flat */
	}
	uint64_t st;
	bool grid = e->lead >= 0 && (e->tl[e->lead].song.tflags & T_GRID);

	if (e->cfg.snap_on && grid) {
		st = div_step(e->beat_q, ENG_G16);
	} else { /* the division closest to 0.1 s */
		int best = ENG_G16;
		int64_t bd = INT64_MAX;

		for (int g = 0; g < ENG_GRIDS; g++) {
			int64_t d = (int64_t)(div_step(e->beat_q, g) >> 32) - GLIDE_FLAT;

			d = d < 0 ? -d : d;
			if (d < bd) {
				bd = d;
				best = g;
			}
		}
		st = div_step(e->beat_q, best);
	}
	int64_t m = e->M + (int64_t)e->cfg.glide_ms * 48;
	int64_t x = (int64_t)((uint64_t)m << 32) - e->g0_q;
	int64_t k = x >= 0 ? (x + (int64_t)st - 1) / (int64_t)st : -((-x) / (int64_t)st);
	int64_t g = (e->g0_q + k * (int64_t)st) >> 32;

	if (g < m) { /* rounding of the Q32.32 point: never sooner than the minimum */
		g = (e->g0_q + (k + 1) * (int64_t)st) >> 32;
	}
	return t0 + (uint64_t)(g - e->M);
}

/* ---- timelines ---- */

/* Song frame of a song's cue point: its downbeat + the cue bar (0 without a tempo). */
static int64_t cue_start(const struct eng_song *s)
{
	if (!s->bpm) {
		return 0;
	}
	uint64_t beat = (uint64_t)2880000u * 65536u / s->bpm; /* song frames */

	return (int64_t)s->downbeat + (int64_t)(s->cue * s->beats_per_bar * beat);
}

/* Song frames for m output frames at a timeline's tempo. */
static int64_t tl_frames(const struct eng_tl *t, int64_t m)
{
	return (int64_t)(((uint64_t)m * (t->inc_q >> 16)) >> 16);
}

/* Start a song's timeline at master frame `at`, bar-aligned: as if it had started at its
 * cue point on the last bar line. A running timeline goes on.
 */
static void tl_start(struct eng *e, int j, int64_t at)
{
	struct eng_tl *t = &e->tl[j];

	if (t->run) {
		return;
	}
	t->S = tl_in(t, cue_start(&t->song)) + tl_frames(t, at - bar_at(e, at));
	t->sfrac = 0;
	t->run = true;
	t->run_at = at;
	t->lp = false;
}

/* Predicted song frame of a timeline at master frame `at` (no loop). */
static int64_t tl_pos(const struct eng *e, int j, int64_t at)
{
	const struct eng_tl *t = &e->tl[j];
	int64_t from = e->M > t->run_at ? e->M : t->run_at;

	return t->run && at > from ? t->S + tl_frames(t, at - from) : t->S;
}

static int tl_find(const struct eng *e, uint32_t lba)
{
	for (int j = 0; j < ENG_SONGS; j++) {
		if (e->tl[j].used && e->tl[j].song.lba == lba) {
			return j;
		}
	}
	return -1;
}

/* s: a struct eng_song, or its bytes at any alignment (a read block) */
static int tl_add(struct eng *e, const void *s)
{
	for (int j = 0; j < ENG_SONGS; j++) {
		struct eng_tl *t = &e->tl[j];

		if (!t->used) {
			memset(t, 0, sizeof(*t));
			memcpy(&t->song, s, sizeof(t->song));
			t->used = true;
			t->bstep = (int8_t)(e->spd_turn ? 0 : tl_bake(e, t)); /* (a step on its way: turned where it lands) */
			t->inc_q = ratio_at(e, &t->song, e->bpm, t->bstep);
			t->S = tl_in(t, cue_start(&t->song));
			return j;
		}
	}
	return -1;
}

/* Free the songs nothing refers to any more (lead, cue, a voice, a previous source). */
static void gc(struct eng *e)
{
	bool ref[ENG_SONGS] = {0};

	for (int n = 0; n < ENG_VOICES; n++) {
		if (e->voice[n].tl >= 0) {
			ref[e->voice[n].tl] = true;
		}
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->slot[n].ptl >= 0) {
			ref[e->slot[n].ptl] = true;
		}
		if (e->slot[n].rtl >= 0) {
			ref[e->slot[n].rtl] = true;
		}
	}
	if (e->lead >= 0) {
		ref[e->lead] = true;
	}
	for (int n = 0; e->scn.st == 2 && e->scn.item == e->cue_idx && n < ENG_SLOTS; n++) {
		if (e->scn.s[n].tl >= 0) {
			ref[e->scn.s[n].tl] = true; /* the cued scene's songs */
		}
	}
	if (e->cue >= 0) {
		ref[e->cue] = true;
	}
	for (int j = 0; j < ENG_SONGS; j++) {
		if (!ref[j]) {
			e->tl[j].used = false;
			e->tl[j].run = false;
		}
	}
}

/* Loop length in a timeline's song frames. */
static int64_t loop_len(const struct eng *e, const struct eng_tl *t, int ex)
{
	uint64_t b = beat_or_nominal(e);
	uint64_t master = ex >= 0 ? b << ex : b >> -ex;

	return (int64_t)(((master >> 16) * (t->inc_q >> 16)) >> 32);
}

static int loop_emax(const struct eng *e)
{
	int bars4 = 4 * e->bpb, x = 0;

	while ((2 << x) <= bars4) {
		x++;
	}
	return x; /* longest 2^x beats within 4 bars */
}

/* ---- voices: block cache, fetch, resampler ---- */


/* The baked wash (engine.h struct eng bk): the levels of the lead's bakes, in a granular set (the
 * lead has none: of the song before's that are still read, whose wash plays on); 0 = none.
 */
static int bk_n(const struct eng *e)
{
	int t = e->lead;

	if (e->cfg.pads != ENG_PAD_GRAIN) {
		return 0;
	}
	return t >= 0 && e->tl[t].used && e->tl[t].song.nbake ? e->tl[t].song.nbake : e->bk.kn;
}

/* The level a voice on stem k of timeline j is to read: the wash's, where the song has that
 * stem washed (its top level at most); else 0, the stem.
 */
static int bk_tgt(const struct eng *e, int j, int k)
{
	const struct eng_song *s = &e->tl[j].song;

	if (e->cfg.pads != ENG_PAD_GRAIN || !s->nbake || !(s->bgrp >> k & 1u)) {
		return 0;
	}
	return e->bk.lvl > s->nbake ? s->nbake : e->bk.lvl;
}

/* The bakes' rate: 24 kHz (1) when every stem is lo-fi. */
static uint8_t bk_sh(const struct eng_song *s)
{
	for (int i = 0; i < ENG_SLOTS; i++) {
		if (s->stem[i].blocks && !s->stem[i].sh) {
			return 0;
		}
	}
	return 1;
}

/* Voice v (its stem's, as allocated) reads its stem's bake at level lv (1 ..) in the stem's place. */
static void bk_src(const struct eng *e, struct eng_voice *v, int lv)
{
	const struct eng_song *s = &e->tl[v->tl].song;

	v->bk = (uint8_t)lv;
	if (!lv) {
		return;
	}
	v->lba = track_at(s, v->stem, lv, e->tl[v->tl].bstep);
	v->frames = (uint32_t)tl_end(&e->tl[v->tl]);
	v->sh = bk_sh(s);
	v->mono = false;
}

/* The slot a voice plays in: a bake's voice is in none (never reversed, at half speed or cut). */
static const struct eng_slot *vslot(const struct eng *e, const struct eng_voice *v)
{
	static const struct eng_slot none = {.va = -1, .vb = -1, .mute = {.v = 1.0f, .tgt = 1.0f}};

	return v->stem >= ENG_SLOTS ? &none : &e->slot[v->slot];
}

static bool aligned(const struct eng *e, int n)
{
	const struct eng_voice *v = &e->voice[n];

	return !vslot(e, v)->rev && !vslot(e, v)->half && !v->det && !v->br && !v->rl; /* (rl: un-reversed, not back yet) */
}

/* Song frames per output frame of a timeline in this block. */
static uint64_t tl_inc(const struct eng *e, const struct eng_tl *t)
{
	(void)e;
	return t->inc_q;
}

static uint64_t voice_inc0(const struct eng *e, int n)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = &e->tl[v->tl];

	if (v->det) {
		float a = e->tape_v < 0.0f ? -e->tape_v : e->tape_v;
		uint64_t inc = vslot(e, v)->half ? t->inc_q >> 1 : t->inc_q;

		return (inc >> 16) * (uint64_t)(a * 65536.0f);
	}
	if (vslot(e, v)->half) {
		return t->inc_q >> 1;
	}
	return tl_inc(e, t);
}

/* x the beat repeat's pitch step while it loops */
static uint64_t voice_inc(const struct eng *e, int n)
{
	uint64_t inc = voice_inc0(e, n);

	return e->voice[n].br && e->brp.sp != 1.0f ? (inc >> 16) * (uint64_t)(e->brp.sp * 65536.0f)
						     : inc;
}

static int cache_slot(const struct eng_voice *v, int32_t b)
{
	for (int i = 0; i < v->ncache; i++) {
		if (v->tag[i] == b && v->st[i] != ST_EMPTY) {
			return i;
		}
	}
	return -1;
}

static bool fetch_slow(struct eng *e, struct eng_voice *v, int64_t f, float *x)
{
	if (f < 0 || f >= (int64_t)v->frames) {
		x[0] = x[1] = 0.0f;
		return true;
	}
	int32_t b = (int32_t)((f >> v->sh) / ENG_FPB);

	if (b != v->dec_id) {
		int s = cache_slot(v, b);

		if (s < 0 || v->st[s] != ST_READY) {
			return false;
		}
		ST_IN();
		if (adpcm_dec_start(&v->ds, v->blk[s], v->dec) != 0) {
			memset(v->dec, 0, sizeof(v->dec));
			v->ds.k = ENG_FPB;
		}
		ST_OUT(ENG_ST_DEC);
		v->dec[1] = v->mono ? v->dec[0] : v->dec[1]; /* a mono stem: its header's left */
		v->dec_id = b;
		v->dsl = (uint8_t)s;
		PROF_BLK();
	}
	int k = (int)((f >> v->sh) - (int64_t)b * ENG_FPB);

	if (k >= v->ds.k) { /* forward: a run ahead; backward needs the block's start anyway */
		int k0 = v->ds.k;

		/* a lo-fi stored frame plays 2^sh frames: as far ahead in time, not 2^sh x (the
		 * 4 stems cross their blocks together: one block's decode peak)
		 */
		ST_IN();
		(v->mono ? adpcm_dec_run1 : adpcm_dec_run)(&v->ds, v->blk[v->dsl], v->dec,
			      v->dir > 0 ? k + 1 + ((e->seg_ah ? e->seg_ah - 1 : DEC_AHEAD) >> v->sh)
					 : ENG_FPB);
		ST_OUT(ENG_ST_DEC);
		PROF_DEC(v->ds.k - k0);
	}
	x[0] = (float)v->dec[2 * k];
	x[1] = (float)v->dec[2 * k + 1];
	return true;
}

/* The decoded block's first song frame; its decoded song frames (lo-fi: 2^sh a stored one). */
static inline int64_t dec_f0(const struct eng_voice *v)
{
	return (int64_t)v->dec_id * (ENG_FPB << v->sh);
}

static inline int64_t dec_len(const struct eng_voice *v)
{
	return (int64_t)v->ds.k << v->sh;
}

/* Source frame f into x: inside the decoded part without a divide, else fetch_slow. */
static inline __attribute__((always_inline)) bool fetch(struct eng *e, struct eng_voice *v,
							 int64_t f, float *x)
{
	int64_t k = f - dec_f0(v);

	if ((uint64_t)k < (uint64_t)dec_len(v) && v->dec_id >= 0 && f < (int64_t)v->frames) {
		k >>= v->sh;
		x[0] = (float)v->dec[2 * k];
		x[1] = (float)v->dec[2 * k + 1];
		return true;
	}
	return fetch_slow(e, v, f, x);
}

static void under_start(struct eng *e, struct eng_voice *v)
{
	if (!v->under) {
		v->under = true;
		v->ufd = -1.0f / ENG_BLOCK;
		if (e->playing && !v->fill && !v->det) {
			uint8_t vn = (uint8_t)(v - e->voice);

			e->underruns++;
			e->flash_under = e->blk + ENG_MS(60);
			jam_out(e, ENG_JE_UNDER, &vn, 1);
		}
	}
}

/* Fill the history around ipos; false (underrun) if a block is missing. */
static bool reprime(struct eng *e, struct eng_voice *v, int64_t pos, uint32_t frac)
{
	float x[4][2];

	v->ipos = pos;
	v->frac = frac;
	for (int i = 0; i < 4; i++) {
		if (!fetch(e, v, pos + (i - 1) * v->dir, x[i])) {
			under_start(e, v);
			return false;
		}
	}
	memcpy(v->h, x, sizeof(x));
	if (v->under) {
		v->under = false;
		v->ufd = 1.0f / ENG_BLOCK;
	}
	return true;
}

/* Same continuous position, new direction: h[1] = the floor in the new direction. */
static void turn(struct eng *e, struct eng_voice *v, int8_t dir)
{
	int64_t p = (int64_t)((uint64_t)v->ipos << 32) + (int64_t)v->frac * v->dir;

	v->dir = dir;
	int64_t ip = dir > 0 ? p >> 32 : -((-p) >> 32);
	uint32_t fr = (uint32_t)((p - (int64_t)((uint64_t)ip << 32)) * dir);

	(void)reprime(e, v, ip, fr);
}

/* A reversed slot's voice plays a loop: backward from the place it was at when it was reversed
 * through the 4 bars of song before it (near the song's start: the whole bars there are), then
 * from that place again. The loop for a voice at place p of its track (Q32.32): its length, 0
 * with less than a bar before p. The bars are the grid's at the song's rate, so the loop stays in
 * time with the stems that play forward (at half speed: the same frames, twice as long).
 */
#define REV_BARS 4

static uint64_t rev_len(const struct eng *e, const struct eng_voice *v, int64_t p)
{
	uint64_t bar = ((beat_or_nominal(e) * e->bpb) >> 16) * (e->tl[v->tl].inc_q >> 16);
	uint64_t n = bar && p > 0 ? (uint64_t)p / bar : 0;

	return bar * (n < REV_BARS ? n : REV_BARS);
}

/* A voice's place (Q32.32) as it stands, whichever way it plays. */
static int64_t voice_place(const struct eng_voice *v)
{
	return (int64_t)((uint64_t)v->ipos << 32) + (int64_t)v->frac * v->dir;
}

/* ... the voice takes the loop that ends at p; false: under a bar in, no loop. */
static bool rev_loop(const struct eng *e, struct eng_voice *v, int64_t p)
{
	uint64_t len = rev_len(e, v, p);

	rev_set(v, len);
	v->rf = 0;
	v->ra = (int32_t)((p - (int64_t)rev_q(v)) >> 32);
	return len != 0;
}

/* ... at its loop's start it goes on by the loop's length: whole frames, the part of a frame
 * carried to the next pass (the voice's own fraction is left alone: a voice on whole frames
 * stays on them, x 1's cost).
 */
static inline void rev_wrap(struct eng_voice *v)
{
	uint32_t acc = (uint32_t)v->rf + v->rq;

	v->rf = (uint16_t)acc;
	v->ipos += (int64_t)v->rl + (acc >> 16);
}

/* Un-reversed, a slot is back where its song is, and never with a gap: its voice goes on in its
 * loop until the song's blocks there are in its ring, then turns (rev_back, at a block's start: a
 * few blocks late at most; REJ_CAP on at the latest, read or not). Those blocks, REJ_N from the
 * song's place `at` on through a Play loop's end to its start, are read ahead beside the path
 * from when the un-reverse is known (hint; rev_leaves), the ring REJ_N - 4 shorter meanwhile.
 */
#define REJ_N    SPD_AHEAD
#define REJ_NEED 5          /* of them in the ring: the turn (the last ones move on with the song; 6: up to 42 ms late at a read every 8, 5: 28) */
#define REJ_CAP  250        /* blocks: 0.5 s (a count in a byte) */

static int rej_path(const struct eng *e, const struct eng_voice *v, int64_t at, int32_t *pb)
{
	const struct eng_tl *t = &e->tl[v->tl];
	bool lp = e->loop_on && t->lp && t->lz > t->la;
	int64_t fpb = (int64_t)ENG_FPB << v->sh;
	int cnt = 0;

	if (lp && at >= t->lz) {
		at = t->la + (at - t->la) % (t->lz - t->la);
	}
	int64_t blk = (at > SPD_LEAD ? at - SPD_LEAD : 0) / fpb;

	for (int k = 0; k < REJ_N; k++, blk++) {
		if (lp && blk * fpb >= t->lz + 2) {
			blk = (t->la > 0 ? t->la : 0) / fpb;
		}
		if (blk * fpb < (int64_t)v->frames) {
			pb[cnt++] = (int32_t)blk;
		}
	}
	return cnt;
}

static bool rej_ready(const struct eng *e, const struct eng_voice *v)
{
	int32_t pb[REJ_N];
	int cnt = rej_path(e, v, e->tl[v->tl].S, pb);

	for (int k = 0; k < cnt && k < REJ_NEED; k++) {
		int s = cache_slot(v, pb[k]);

		if (s < 0 || v->st[s] != ST_READY) {
			return false;
		}
	}
	return true;
}

/* Voice n, in its reversed loop, is about to leave it, or may at any block: un-reversed and
 * waiting for its blocks; its Track held with fwd tapped; a reset (or a speed return) due on its
 * beat; a snap-back hold that began with the slot forward; a song coming into its slot under a bar
 * in (the slot is un-reversed when it starts: voice_start). *at: the song's place it goes to.
 */
static bool rev_leaves(const struct eng *e, int n, int64_t *at)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_slot *s = vslot(e, v);

	if (!v->rl || v->hold || v->bk & BK_FROZEN) {
		return false;
	}
	*at = e->tl[v->tl].S;
	if (v->rj || (s->setup && s->rev && s->prev) ||
	    (e->snb.st && !s->setup && s->rev && !(e->snb.rev >> v->slot & 1u))) {
		return true;
	}
	if (e->rejoin && s->rev && !s->setup) {
		*at = tl_pos(e, v->tl, e->rejoin);
		return true;
	}
	if (s->rev && !s->setup && n == s->va && s->vb >= 0 && e->voice[s->vb].hold && e->voice[s->vb].dir > 0) {
		*at = tl_pos(e, v->tl, e->voice[s->vb].start);
		return true;
	}
	return false;
}

static void rev_out(struct eng *e, struct eng_voice *v)
{
	v->rj = 0;
	v->rl = 0;
	v->dir = 1;
	(void)reprime(e, v, e->tl[v->tl].S, tl_frac(&e->tl[v->tl]));
}

/* At a block's start: the voices un-reversed and waiting turn onto their songs. */
static void rev_back(struct eng *e)
{
	for (int n = 0; n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		if (v->tl < 0 || !v->rj || v->det || v->bk & BK_FROZEN) {
			continue; /* (in a brake: it lands on its song, tape_land) */
		}
		if (!e->playing || rej_ready(e, v) || v->rj == 1) {
			rev_out(e, v);
		} else {
			v->rj--;
		}
	}
}

/* One output sample's advance of a voice (aligned voices wrap with the master loop). */
static inline __attribute__((always_inline)) void advance(struct eng *e, int n, uint64_t inc)
{
	struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = &e->tl[v->tl];
	uint64_t acc = (uint64_t)v->frac + inc;
	uint32_t steps = (uint32_t)(acc >> 32);

	v->frac = (uint32_t)acc;
	while (steps--) {
		v->ipos += v->dir;
		if (v->br && v->ipos >= e->brp.lz) {
			br_wrap(e, v);
			continue;
		}
		if (e->loop_on && t->lp && aligned(e, n) && v->ipos >= t->lz) {
			(void)reprime(e, v, v->ipos - (t->lz - t->la), v->frac);
			continue;
		}
		if (v->rl && v->ipos <= v->ra && rev_on(v)) {
			rev_wrap(v);
			(void)reprime(e, v, v->ipos, v->frac);
			continue;
		}
		if (v->under) {
			continue;
		}
		/* not memmove: a call per source frame */
		v->h[0][0] = v->h[1][0];
		v->h[0][1] = v->h[1][1];
		v->h[1][0] = v->h[2][0];
		v->h[1][1] = v->h[2][1];
		v->h[2][0] = v->h[3][0];
		v->h[2][1] = v->h[3][1];
		if (!fetch(e, v, v->ipos + 2 * v->dir, v->h[3])) {
			under_start(e, v);
		}
	}
}

/* 4-point, 3rd-order Hermite (the same polynomial, 15 operations); t = 0 gives x1 exactly. */
static inline float hermite(float x0, float x1, float x2, float x3, float t)
{
	float c = 0.5f * (x2 - x0), v = x1 - x2, w = c + v;
	float a = w + v + 0.5f * (x3 - x1), b = w + a;

	return ((a * t - b) * t + c) * t + x1;
}

/* The path of a voice in the freeze's loop: the loop's blocks, from where it is on to the end it
 * plays toward and then back through the rest. All of them stay on the path, so in the cache,
 * for as long as the freeze is held: the voice turns around on blocks it has.
 */
static int frz_path(const struct eng *e, const struct eng_voice *v, int32_t *pb, int max)
{
	int64_t fpb = (int64_t)ENG_FPB << v->sh, a = e->bk.fz[v->slot] - 3, z = a + BK_FZ * fpb + 6;
	int32_t lo = (int32_t)((a > 0 ? a : 0) / fpb), hi = (int32_t)((z < (int64_t)v->frames ? z : (int64_t)v->frames - 1) / fpb);
	int32_t at = (int32_t)((v->ipos > 0 ? v->ipos : 0) / fpb);
	int cnt = 0;

	at = at < lo ? lo : at > hi ? hi : at;
	for (int32_t b = at; cnt < max && b >= lo && b <= hi; b += v->dir) {
		pb[cnt++] = b;
	}
	for (int32_t b = at - v->dir; cnt < max && b >= lo && b <= hi; b -= v->dir) {
		pb[cnt++] = b;
	}
	return cnt;
}

/* The play path of a voice: the source blocks it needs next, in order (loop wrap for
 * aligned voices). Returns the count.
 */
static int path(const struct eng *e, int n, int32_t *pb, int max)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = &e->tl[v->tl];
	bool lp = (e->loop_on && t->lp && aligned(e, n)) || v->br;
	int64_t la = v->br ? e->brp.la : t->la, lz = v->br ? e->brp.lz : t->lz;
	int64_t f = v->ipos - v->dir; /* h[0] */
	int64_t fpb = (int64_t)ENG_FPB << v->sh;
	int64_t to;
	int32_t toff;
	int cnt = 0;

	if (!v->frames) {
		return 0;
	}
	if (v->bk & BK_FROZEN) {
		return frz_path(e, v, pb, max);
	}
	int jd;

	if (max > v->npath - (SPD_AHEAD - 4) &&
	    (spd_ahead(e, n, &to, &toff) || pending_on(e, A_LROLL, -1) || jam_lp_voice(e, n, &to, &jd) || rev_leaves(e, n, &to))) {
		/* a speed's step, a Play loop's move, a replayed jam's loop point on its way: room for the blocks it goes to */
		max = v->npath - (SPD_AHEAD - 4);
	}
	if (rev_on(v) && v->dir < 0) {
		/* a reversed slot's loop: back through its blocks to its start, then from its end (the
		 * frames the voice fetches around both: 2 below the start, 2 above the end with the
		 * carried part of a frame; the part of a loop past the song's end has no blocks)
		 */
		int64_t lo = (int64_t)v->ra - 1, hi = (int64_t)v->ra + v->rl + 2;

		lo = lo > 0 ? lo : 0;
		hi = hi < (int64_t)v->frames - 1 ? hi : (int64_t)v->frames - 1;
		if (hi < lo) {
			return 0;
		}
		f = f < lo ? lo : f > hi ? hi : f;
		for (int32_t b = (int32_t)(f / fpb); cnt < max;) {
			pb[cnt++] = b;
			b = b > (int32_t)(lo / fpb) ? b - 1 : (int32_t)(hi / fpb);
			if (b == pb[0]) {
				break; /* the loop is all on the path */
			}
		}
		return cnt;
	}
	if (f < 0 && v->dir > 0) {
		f = 0; /* the song's first frames: h[0] is silence before the start */
	}
	int32_t b = f >= 0 ? (int32_t)(f / fpb) : 0; /* f's block, stepped (one divide) */

	for (int guard = 0; cnt < max && guard < 2 * max; guard++) {
		if (f < 0 || f >= (int64_t)v->frames) {
			break;
		}
		bool dup = false;

		for (int i = 0; lp && i < cnt; i++) { /* without a loop the blocks only move on */
			dup |= pb[i] == b;
		}
		if (!dup) {
			pb[cnt++] = b;
		} else if (lp) {
			break; /* the loop is all on the path */
		}
		if (v->dir > 0) {
			f = ((int64_t)b + 1) * fpb;
			b++;
			/* (the voice fetches 2 frames past the end before it wraps: an end in a block's last
			 * 2 frames has the next block on the path too, where the song has one)
			 */
			if (lp && (f >= lz + 2 || f >= (int64_t)t->song.frames)) {
				f = la;
				b = f >= 0 ? (int32_t)(f / fpb) : 0;
			}
		} else {
			f = (int64_t)b * fpb - 1;
			b--;
		}
	}
	return cnt;
}

/* Ring full enough to sound: the path's first npath - FILL_SLACK blocks are in. The whole
 * path would be a moving target for a voice that fills while its timeline runs (one block
 * is always in flight at its front).
 */
#define FILL_SLACK 4

static bool ring_ready(const struct eng *e, int n)
{
	int32_t pb[ENG_CACHE];
	const struct eng_voice *v = &e->voice[n];
	int cnt = path(e, n, pb, v->npath - FILL_SLACK);

	for (int i = 0; i < cnt; i++) {
		int s = cache_slot(v, pb[i]);

		if (s < 0 || v->st[s] != ST_READY) {
			return false;
		}
	}
	return true;
}

/* A snap-back hold's end is a jump for this voice (a slot back at full speed forward rejoins
 * its timeline; a loop that was on takes its songs back in, *la / *len): read ahead around
 * where it would land now, every block of the hold.
 */
static bool snb_hint(const struct eng *e, const struct eng_voice *v, const struct eng_slot *s,
		     int64_t *la, int64_t *len)
{
	const struct eng_tl *t = &e->tl[v->tl];
	bool jump = ((s->rev || s->half) && !((e->snb.rev | e->snb.half) >> v->slot & 1u)) ||
		    (s->rev && !(e->snb.rev >> v->slot & 1u)); /* (out of a reversed loop: the timeline, at half speed too) */

	*len = 0;
	if (e->snb.loop && (e->snb.lp >> v->tl & 1u)) {
		*la = e->snb.la[v->tl];
		*len = loop_len(e, t, e->snb.loop_e);
		jump |= !t->lp || t->la != *la || t->lz != *la + *len;
	}
	return jump;
}

/* A Play loop moved by its length (Play held + rocker, dir the way) at master frame `at`: the
 * blocks voice n plays from there, on through the moved loop's end to its start. They are read
 * ahead of the move (hint), and the move waits for them (lroll_ready): it is asked again 16 ms
 * on, then 32, 64 .. (the action's arg counts the times), so that a slow card has the time too.
 * The loop moves by its own length, so whenever it goes it is in time.
 */
#define LROLL_AHEAD SPD_AHEAD /* (as a speed step's: the 4 beside the ring and 4 of the ring's last) */

static int lroll_path(const struct eng *e, int n, int dir, int64_t at, int32_t *pb)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = &e->tl[v->tl];
	int64_t len = t->lz - t->la, fpb = (int64_t)ENG_FPB << v->sh, p = tl_pos(e, v->tl, at);
	int cnt = 0;

	if (!t->lp || len <= 0 || !aligned(e, n) || v->hold) {
		return 0;
	}
	p = (p >= t->lz ? t->la + (p - t->la) % len : p) + len * dir;
	p = p > SPD_LEAD ? p - SPD_LEAD : 0; /* (the frames before it that its interpolator reads) */
	int64_t blk = p / fpb;

	for (int k = 0; k < LROLL_AHEAD; k++, blk++) {
		if (blk * fpb >= t->lz + len * dir + 2) {
			blk = (t->la + len * dir) / fpb; /* (block by block through the loop's end, as its path goes) */
		}
		if (blk >= 0 && blk * fpb < (int64_t)v->frames) {
			pb[cnt++] = (int32_t)blk;
		}
	}
	return cnt;
}

static bool lroll_ready(const struct eng *e, int dir)
{
	int32_t pb[LROLL_AHEAD];

	for (int n = 0; n < ENG_VOICES; n++) {
		const struct eng_voice *v = &e->voice[n];

		for (int k = v->tl >= 0 && v->frames ? lroll_path(e, n, dir, e->M, pb) : 0; k--;) {
			int c = cache_slot(v, pb[k]);

			if (c < 0 || v->st[c] != ST_READY) {
				return false;
			}
		}
	}
	return true;
}

/* Jump prefetch: where a voice goes next. A hot cue jump due on its grid point; a Track setup held (the timeline when it rejoins,
 * else the same place in its new direction); a brake about to land (the
 * timeline at the landing); a slot the snap-back hold will put back at full speed
 * forward (the timeline); a replayed jam past its end, which loops on a bar line to come (the
 * start state's place); a loop that is on, which may be let go at any block (the song past its end).
 */
static int hint(const struct eng *e, int n, int32_t *pb)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_slot *s = vslot(e, v);
	int64_t base = -1, wa = 0, wl = 0;
	int dir = 1, cnt = 0;
	int32_t toff = 0;
	bool on = false;

	for (int i = 0; i < e->npend; i++) { /* a Play loop's move on its grid point */
		if (e->pend[i].act == A_LROLL) {
			return lroll_path(e, n, e->pend[i].arg < 0 ? -1 : 1, e->pend[i].at, pb);
		}
	}
	for (int i = 0; v->tl == e->lead && i < e->npend; i++) { /* a hot cue jump on its grid point */
		if (e->pend[i].act == A_HCUE) {
			base = hcue_frame(&e->tl[v->tl].song, e->pend[i].arg);
			base = base < 0 ? base : tl_in(&e->tl[v->tl], base);
		}
	}
	if (base >= 0) {
		/* the cue: read ahead of the jump */
	} else if (spd_ahead(e, n, &base, &toff)) {
		on = true; /* a song speed's step on its way: the new track's blocks from where it lands */
	} else if (rev_leaves(e, n, &base)) {
		return rej_path(e, v, base, pb); /* out of its reversed loop: the song's blocks where it goes */
	} else if (v->br) {
		base = e->tl[v->tl].S; /* a beat repeat rejoins its timeline */
	} else if (e->snb.st && !s->setup && snb_hint(e, v, s, &wa, &wl)) {
		const struct eng_tl *t = &e->tl[v->tl];

		base = t->S; /* a snap-back hold's way back: it may be the next block */
		if (t->lp && t->lz - base <= 2 * (ENG_FPB << v->sh)) {
			base = t->la; /* a loop made in the hold wraps first: from its start */
		}
	} else if (e->rejoin && (s->rev || s->half) && !s->setup) {
		const struct eng_tl *t = &e->tl[v->tl];

		base = tl_pos(e, v->tl, e->rejoin); /* a speed return / reset due on the beat */
		if (e->loop_on && t->lp && base >= t->lz && t->lz > t->la) {
			base = t->la + (base - t->la) % (t->lz - t->la); /* inside the loop */
		}
	} else if (v->det && e->tape == TAPE_START) {
		if (s->rev || s->half) {
			return 0;
		}
		int64_t at = e->M + (int64_t)(e->tape_T - e->tape_t);

		base = tl_pos(e, v->tl, at);
	} else if (e->jam.mode == ENG_JAM_PLAY &&
		   (e->jam.lp & 1u || (!s->setup && !(e->loop_on && e->tl[v->tl].lp))) &&
		   (cnt = jam_lp_path(e, n, pb)) > 0) {
		return cnt; /* (before the end event: only where the log's last moves ask for no blocks) */
	} else if (e->loop_on && e->tl[v->tl].lp && aligned(e, n) && !s->setup && !v->under && !e->bk.dip) {
		/* a loop let go plays on past its end: the blocks from there on (rings that fill first) */
		base = e->tl[v->tl].lz;
		on = true;
	} else {
		bool rev = s->rev ^ s->prev, half = s->half ^ s->phalf;

		if (!s->setup || (rev == s->rev && half == s->half)) {
			return 0;
		}
		base = !rev && (!half || s->rev) ? e->tl[v->tl].S : v->ipos; /* (out of a reversed loop: the timeline always) */
		dir = rev ? -1 : 1;
	}
	static const int8_t ord[ENG_CACHE - 24] = {0, 1, -1, 2}; /* fits beside the path */

	for (int k = 0; k < (toff ? SPD_AHEAD : ENG_CACHE - 24); k++) {
		int64_t f = base + (int64_t)(on ? k : ord[k]) * dir * (ENG_FPB << v->sh);

		if (wl > 0) { /* the loop that comes back: its next blocks in play order, around its end */
			int64_t bs = ENG_FPB << v->sh, lo = wa / bs, nb = (wa + wl - 1) / bs - lo + 1;
			int64_t b = (wa + (base - wa) - floordiv(base - wa, wl) * wl) / bs + k - lo;

			f = (lo + b - floordiv(b, nb) * nb) * bs;
		}
		if (toff) {
			pb[cnt++] = spd_blk(e, v, base, k) + toff;
		} else if (f >= 0 && f < (int64_t)v->frames) {
			pb[cnt++] = (int32_t)(f / (ENG_FPB << v->sh));
		}
	}
	return cnt;
}

/* cache_slot over a 64-block window: one pass over the cache, then a lookup per block (the
 * schedule asks for every block of every path). Outside the window: cache_slot.
 */
struct cmap {
	int32_t base;
	int8_t m[64];
};

static void cmap_make(const struct eng_voice *v, int32_t b0, struct cmap *c)
{
	c->base = b0 - 32;
	memset(c->m, -1, sizeof(c->m));
	for (int i = v->ncache - 1; i >= 0; i--) { /* the lowest slot wins, as in cache_slot */
		uint32_t d = (uint32_t)(v->tag[i] - c->base);

		if (v->st[i] != ST_EMPTY && d < 64u) {
			c->m[d] = (int8_t)i;
		}
	}
}

static int cmap_slot(const struct eng_voice *v, const struct cmap *c, int32_t b)
{
	uint32_t d = (uint32_t)(b - c->base);

	return d < 64u ? c->m[d] : cache_slot(v, b);
}

static bool in_list(const int32_t *pb, int cnt, int32_t b)
{
	for (int i = 0; i < cnt; i++) {
		if (pb[i] == b) {
			return true;
		}
	}
	return false;
}

/* A steady voice (playing on its timeline, ring filled) whose first missing path block k is
 * followed by fewer than READ_BATCH missing ones: its request waits (the caller checks that
 * the block is BATCH_SLACK away), so reads go in runs, not a block at a time.
 */
static bool batch_wait(const struct eng_voice *v, const struct cmap *cm, const int32_t *pb, int k,
		       int cnt)
{
	int run = 1;

	if (v->det || v->hold || v->fill || v->br || v->under) {
		return false;
	}
	while (run < READ_BATCH && k + run < cnt && pb[k + run] == pb[k] + run * v->dir &&
	       cmap_slot(v, cm, pb[k + run]) < 0) {
		run++;
	}
	return run < READ_BATCH;
}

/* Earliest deadline first: the voice whose first missing path block comes soonest (in
 * output frames at its speed; a voice held for a switch from its start), then a run of up to
 * ENG_READ_MAX contiguous blocks. A cued song's header goes when every ring is well filled.
 */
static void schedule(struct eng *e)
{
	int32_t pb[ENG_VOICES][ENG_CACHE];
	int cnt[ENG_VOICES], npath[ENG_VOICES] = {0};
	int best = -1, bk = 0;
	uint64_t bd = UINT64_MAX;

	if (e->rd.busy || (e->jam.mode == ENG_JAM_LOAD && e->jam.at >= 2)) {
		return; /* a take: rbuf[0] holds the start state until the next block recalls it */
	}
	if (e->jam.mode == ENG_JAM_LOAD) { /* a take: its start state first, before any voice */
		e->jam.at = 1;
		e->rd.busy = true;
		e->rd.voice = RD_JAM;
		e->rd.n = 1;
		e->port.read(e->port.ctx, e->jam.lba + 1, 1, &e->rbuf[0][0]);
		return;
	}
	for (int n = 0; n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		cnt[n] = 0;
		if (v->tl < 0 || !v->frames) {
			continue;
		}
		npath[n] = cnt[n] = path(e, n, pb[n], v->npath);
		int h = hint(e, n, pb[n] + cnt[n]);
		int all = cnt[n] + h;
		uint64_t wait = v->hold && v->start > e->M ? (uint64_t)(v->start - e->M) : 0;
		struct cmap cm;

		cmap_make(v, all ? pb[n][0] : 0, &cm);
		/* the first missing block of the path, and of the jump prefetch */
		for (int part = 0; part < 2; part++) {
			for (int k = part ? cnt[n] : 0; k < (part ? all : cnt[n]); k++) {
				if (cmap_slot(v, &cm, pb[n][k]) >= 0) {
					continue;
				}
				uint64_t inc = voice_inc(e, n) >> 16;
				uint64_t d = part ? (uint64_t)(HINT_AT + k - cnt[n]) * (ENG_FPB << v->sh)
						  : wait + ((uint64_t)k * (ENG_FPB << v->sh) << 16) / (inc ? inc : 1);

				int64_t beat = ((e->g0_q + (int64_t)e->beat_q) >> 32) - e->M + (int64_t)(k - cnt[n]) * (ENG_FPB << v->sh);

				if (part && e->spd_turn && e->bpm_steps == 1 && (uint64_t)beat > d) {
					d += (uint64_t)beat - d; /* a speed's tracks: wanted from their beat on, no sooner than a jump's */
				}
				if (!part && d > BATCH_SLACK && batch_wait(v, &cm, pb[n], k, cnt[n])) {
					break; /* a ring with room to spare: its next request waits */
				}
				if (d < bd) {
					bd = d;
					best = n;
					bk = k;
				}
				break;
			}
		}
		cnt[n] = all;
	}
	if (e->hdr_want >= 0 && (best < 0 || bd > HDR_SLACK)) {
		e->rd.busy = true;
		e->rd.voice = RD_HDR;
		e->rd.n = 1;
		e->rd.item = e->hdr_want;
		e->port.read(e->port.ctx, e->items[e->hdr_want].lba, 1, &e->rbuf[0][0]);
		return;
	}
	if ((best < 0 || bd > HDR_SLACK) && scene_sched(e)) {
		return; /* the cued scene and its songs' headers */
	}
	if ((best < 0 || bd > HDR_SLACK) && note_sched(e)) {
		return; /* note-track windows: at header priority */
	}
	if (best < 0) {
		return;
	}
	struct eng_voice *v = &e->voice[best];
	int32_t first = pb[best][bk];
	int run = 1, top = bk < npath[best] ? npath[best] : cnt[best];
	/* the way the blocks go from there: the voice's, or the other way (the blocks a reversed
	 * slot goes back to its song on: one read, not a read each)
	 */
	int sd = bk + 1 < top && pb[best][bk + 1] == first - v->dir ? -v->dir : v->dir;

	while (run < ENG_READ_MAX && bk + run < top &&
	       pb[best][bk + run] == first + run * sd &&
	       cache_slot(v, pb[best][bk + run]) < 0) {
		run++;
	}
	/* free cache slots: empty, or ready and off the path (never the decoded block); the path
	 * as a bitmap over a 64-block window, in_list outside it
	 */
	int got = 0;
	int32_t wb = cnt[best] ? pb[best][0] - 32 : 0;
	uint64_t on = 0;

	for (int k = 0; k < cnt[best]; k++) {
		uint32_t d = (uint32_t)(pb[best][k] - wb);

		on |= d < 64u ? (uint64_t)1 << d : 0;
	}
	for (int i = 0; i < v->ncache && got < run; i++) {
		uint32_t d = (uint32_t)(v->tag[i] - wb);
		bool listed = d < 64u ? (on >> d & 1u) != 0 : in_list(pb[best], cnt[best], v->tag[i]);

		if (v->st[i] == ST_EMPTY || (v->st[i] == ST_READY && !listed)) {
			e->rd.slot[got++] = (uint8_t)i;
		}
	}
	if (!got) {
		return;
	}
	run = got;
	int32_t lo = sd > 0 ? first : first - (run - 1);

	for (int i = 0; i < run; i++) {
		uint8_t s = e->rd.slot[i];

		v->tag[s] = lo + i;
		v->st[s] = ST_PEND;
		if (v->dec_id == lo + i) {
			v->dec_id = -1;
		}
	}
	e->rd.busy = true;
	e->rd.voice = (uint8_t)best;
	e->rd.n = (uint8_t)run;
	e->port.read(e->port.ctx, v->lba + (uint32_t)lo, (uint32_t)run, &e->rbuf[0][0]);
}

static void header_done(struct eng *e, bool ok)
{
	struct eng_song s;
	int32_t i = e->rd.item;

	if (i <= -2) {
		scene_hdr(e, -2 - (int)i, ok);
		return;
	}
	if (e->items[i].kind == ENG_IT_SCENE || e->items[i].kind == ENG_IT_JAM) {
		scene_done(e, i, ok);
		return;
	}
	if (i != e->hdr_want) {
		return; /* the cue moved on meanwhile */
	}
	e->hdr_want = -1;
	if (!ok || eng_song_parse(e->rbuf[0], e->items[i].lba, e->items[i].blocks, &s) != 0) {
		nack(e, ENG_NK_SONG); /* a missing or broken song */
		return;
	}
	int j = tl_add(e, &s);

	if (j < 0) {
		nack(e, ENG_NK_VOICE);
		return;
	}
	e->cue = (int8_t)j;
}

static void read_done(struct eng *e, bool ok)
{
	if (!e->rd.busy) {
		return;
	}
	e->rd.busy = false;
	e->rd.done = true;
	e->reads++;
	e->read_errors += !ok;
	if (e->rd.voice == RD_HDR) {
		header_done(e, ok);
		return;
	}
	if (e->rd.voice == RD_DROP) {
		return;
	}
	if (e->rd.voice == RD_JAM) {
		e->jam.at = ok ? 2 : 3; /* LOAD: recalled at the next block start (rbuf[0] kept) */
		return;
	}
	if (e->rd.voice == RD_NTH || e->rd.voice == RD_NOTE) {
		note_done(e, ok);
		return;
	}
	struct eng_voice *v = &e->voice[e->rd.voice];

	for (int i = 0; i < e->rd.n; i++) {
		uint8_t s = e->rd.slot[i];

		if (ok && s == v->dsl && v->dec_id >= 0) { /* its source goes: decode the rest first */
			PROF_DEC(ENG_FPB - v->ds.k);
			(v->mono ? adpcm_dec_run1 : adpcm_dec_run)(&v->ds, v->blk[s], v->dec, ENG_FPB);
		}
		if (ok) {
			memcpy(v->blk[s], e->rbuf[i], 512);
		}
		v->st[s] = ok ? ST_READY : ST_EMPTY;
		v->tag[s] = ok ? v->tag[s] : -1;
	}
}

/* Read rate of a voice at inc (Q32.32), blocks/s Q16. */
static uint64_t vrate(uint64_t inc_q, bool half)
{
	return (uint64_t)BLK_PER_S_Q16 * ((half ? inc_q >> 1 : inc_q) >> 16) >> 16;
}

/* The voices' read rate, blocks/s Q16: 95 blk/s x speed each (slot n's at half speed `half`;
 * held = the queued voices too), + 2 voices' worth while the master record holds its reserve
 * (its writes: bandwidth and their CPU).
 */
static uint64_t read_rate(const struct eng *e, int n, bool half, bool held)
{
	uint64_t sum = e->jam.ar ? 2 * vrate((uint64_t)1 << 32, false) : 0;

	for (int i = 0; i < ENG_VOICES; i++) {
		const struct eng_voice *v = &e->voice[i];

		if (v->tl < 0 || !v->frames || (v->hold && !held)) {
			continue;
		}
		bool h = v->slot == n && v->stem < ENG_SLOTS ? half : vslot(e, v)->half;

		sum += vrate(inc_cnt(e, v->tl), h) >> v->sh; /* lo-fi: 2^sh fewer blocks */
	}
	return sum;
}

/* Admission: the read rate plus extra <= 0.6 x capacity; with a tempo step on its way, where
 * it lands too.
 */
static bool admit(struct eng *e, int n, bool half, uint64_t extra)
{
	uint64_t now = read_rate(e, n, half, true), to;

	e->land = e->bpm_steps != 0;
	to = read_rate(e, n, half, true);
	e->land = false;
	return ((to > now ? to : now) + extra) * 10 <= (uint64_t)e->capacity * 6 * 65536u;
}

/* The reads' CPU, cycles per frame: per request + per block at the read rate (a queued voice
 * fills its ring once, then waits: free, as its rendering); schedule() issues at most one
 * request per audio block.
 */
static int read_cost(const struct eng *e)
{
	uint64_t b = read_rate(e, -1, false, false), rq = (uint64_t)(ENG_RATE / ENG_BLOCK) << 16;

	rq = b / READ_BATCH < rq ? b / READ_BATCH : rq; /* a request per READ_BATCH blocks */
	return (int)((rq * e->cfg.rd_req_us + b * e->cfg.rd_blk_us) * ENG_CPU_FRAME / 1000000u >> 16);
}

static bool cpu_ok(struct eng *e);
#define LAD_N   5 /* the band bank's shedding ladder (lad_tab) */
#define LAD_LOW 3 /* its last step for all but a washed stem's crossfade: 5 bands */
static bool lad_fit(struct eng *e, int last);
static bool lad_fading(const struct eng *e);
static bool lad_down(struct eng *e, int last);
static void lad_tick(struct eng *e);
static bool room(struct eng *e);
static void gr_reset(struct eng *e);
static void gr_apply(struct eng *e);
static void gr_out(struct eng *e, bool back);
static void gr_key(struct eng *e);
static void gr_act(struct eng *e, int n, bool on);
static void gr_fader(struct eng *e, int n, uint16_t val, int thaw);
static void gr_latch(struct eng *e, bool on);
static void bk_reset(struct eng *e);
static void bk_apply(struct eng *e);
static void bk_key(struct eng *e, int k, bool dn);
static void bk_fn_up(struct eng *e);
static void bk_lift(struct eng *e, bool fast);
static void bk_tick(struct eng *e);
static bool bk_move(const struct eng *e);
static bool bk_busy(struct eng *e);
static void punch_key(struct eng *e, int k, bool dn);
static int cpu_shed(struct eng *e, bool live);

/* A free voice, -1: none. Voices 1-4 (long rings) first; 7-8 not while the master record holds
 * their caches.
 */
static int voice_spare(const struct eng *e)
{
	for (int i = 0; i < (e->jam.ar ? ENG_VOICES - 2 : ENG_VOICES); i++) {
		if (e->voice[i].tl < 0 && i != e->lv.vn) {
			return i;
		}
	}
	return -1;
}

/* Voice v reads the track its stem has now (the stem, its track at the timeline's baked speed,
 * or its bake at the wash's level): silent until its ring is full. keep: the new track as
 * blocks from the old one; its blocks read ahead (spd_ahead) stay, nothing else does.
 */
static void voice_track(struct eng *e, struct eng_voice *v, int32_t keep)
{
	const struct eng_song *s = &e->tl[v->tl].song;
	int k = v->stem;
	uint32_t was = v->lba;

	if (e->rd.busy && e->rd.voice == v - e->voice) {
		e->rd.voice = RD_DROP;
	}
	v->dec_id = -1;
	v->lba = track_at(s, k, 0, e->tl[v->tl].bstep);
	v->frames = s->stem[k].blocks ? (uint32_t)tl_end(&e->tl[v->tl]) : 0;
	v->sh = s->stem[k].sh;
	v->mono = s->mono >> k & 1u;
	v->under = v->fill = true;
	bk_src(e, v, bk_tgt(e, v->tl, k));
	for (int i = 0; i < ENG_CACHE; i++) {
		if (keep && v->lba == was + (uint32_t)keep && v->st[i] == ST_READY && v->tag[i] >= keep &&
		    (int64_t)(v->tag[i] - keep) * (ENG_FPB << v->sh) < (int64_t)v->frames) {
			v->tag[i] -= keep;
			continue;
		}
		v->tag[i] = -1;
		v->st[i] = ST_EMPTY;
	}
}

static int voice_alloc(struct eng *e, int slot, int j, int k)
{
	const struct eng_song *s = &e->tl[j].song;
	int n = voice_spare(e);

	if (n < 0) {
		return -1;
	}
	struct eng_voice *v = &e->voice[n];

	v->tl = (int8_t)j;
	v->stem = (uint8_t)k;
	v->slot = (uint8_t)slot;
	voice_track(e, v, 0);
	v->trim = s->stem[k].gain;
	v->dir = e->slot[slot].rev ? -1 : 1;
	v->ipos = e->tl[j].S;
	v->frac = 0;
	v->hold = v->det = v->br = v->stale = false;
	v->uf = v->ufd = 0.0f;
	v->rl = 0;
	v->rj = 0;
	return n;
}

static void voice_free(struct eng *e, int n)
{
	if (n < 0) {
		return;
	}
	if (e->brp.v == n) {
		br_clear(e);
	}
	e->voice[n].tl = -1;
	e->voice[n].frames = 0;
	if (e->rd.busy && e->rd.voice == n) {
		e->rd.voice = RD_DROP;
	}
}

/* A voice starts playing on its timeline now (a switch fires, or a fader leaves 0). */
static void voice_start(struct eng *e, int n)
{
	struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = &e->tl[v->tl];

	v->hold = false;
	v->ipos = t->S;
	v->frac = tl_frac(t);
	if (vslot(e, v)->rev) { /* into a reversed slot */
		const struct eng_slot *s = &e->slot[v->slot];
		const struct eng_voice *a = s->va >= 0 && s->va != n ? &e->voice[s->va] : NULL;

		if (s->xown == X_BAKE && a && a->rl) { /* a wash's move: the loop its stem is in */
			v->ra = a->ra;
			v->rl = a->rl;
			v->rq = a->rq;
			v->rf = a->rf;
			v->dir = -1;
		} else if (rev_loop(e, v, (int64_t)((uint64_t)t->S << 32) + tl_frac(t))) {
			v->dir = -1; /* the bars before where it comes in */
		} else {
			/* under a bar into its song: no loop, so the slot plays forward from here (as the
			 * gesture refused: the flash), the voice that goes out back on its song too
			 */
			v->dir = 1;
			slot_play(e, v->slot, false, s->half, false);
			nack(e, ENG_NK_RANGE);
		}
	}
	if (ring_ready(e, n) && reprime(e, v, t->S, tl_frac(t))) {
		v->fill = false;
		v->uf = 1.0f;
		v->ufd = 0.0f;
	} else {
		v->fill = v->under = true;
	}
}

/* ---- transitions ---- */

static void live_release(struct eng *e);
static void live_arm(struct eng *e, bool loud);

/* The stem of song j that slot n takes: the same role as its stem now, else the slot's. */
static int stem_for(const struct eng *e, int n, int j)
{
	const struct eng_slot *s = &e->slot[n];
	const struct eng_song *to = &e->tl[j].song;
	int role = n;

	if (s->va >= 0) {
		const struct eng_voice *a = &e->voice[s->va];

		role = e->tl[a->tl].song.stem[a->stem].role;
	}
	for (int k = 0; k < ENG_SLOTS; k++) {
		if (to->stem[k].blocks && to->stem[k].role == role) {
			return k;
		}
	}
	return s->va >= 0 ? e->voice[s->va].stem : n;
}

/* Where slot n goes in direction d (+1: the cued song, -1: its previous source as it was at
 * the mix-in entry); false when there is nothing to go to or it is there already.
 */
static bool target(const struct eng *e, int n, int d, int *j, int *k)
{
	const struct eng_slot *s = &e->slot[n];

	if (d > 0) {
		if (scene_cued(e)) {
			return scene_src(e, n, j, k); /* the scene's source for slot n */
		}
		if (e->cue < 0) {
			return false;
		}
		unsigned sw = e->nitems ? e->items[e->cue_idx].swap : 0u;

		*j = e->cue;
		*k = stem_for(e, n, e->cue);
		for (int m = 0; sw && m < ENG_SLOTS; m++) { /* a role swap: the role slot n takes */
			const struct eng_song *to = &e->tl[e->cue].song;

			*k = to->stem[m].blocks && to->stem[m].role == (sw >> (2 * n) & 3u) ? m : *k;
		}
	} else {
		if (s->rtl < 0) {
			return false;
		}
		*j = s->rtl;
		*k = s->rstem;
	}
	return s->va < 0 || e->voice[s->va].tl != *j || e->voice[s->va].stem != *k;
}

static void pend_add(struct eng *e, uint8_t a, int8_t arg, int64_t at, int64_t anchor)
{
	e->pend[e->npend++] = (struct eng_pend){.act = a, .arg = arg, .at = at, .anchor = anchor};
	e->jam.snap = at; /* the key event being applied: its snap offset goes in the jam */
}

static void unqueue(struct eng *e, uint8_t a, int arg)
{
	int k = 0;

	for (int i = 0; i < e->npend; i++) {
		if (e->pend[i].act != a || (arg >= 0 && e->pend[i].arg != arg)) {
			e->pend[k++] = e->pend[i];
		}
	}
	e->npend = (uint8_t)k;
}

/* Slot n's incoming voice starts: its crossfade runs (auto), waits (fader) or cuts. */
static void voice_go(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];

	voice_start(e, s->vb);
	if (s->xown == X_FADER || s->xown == X_BAKE) { /* (a bake's: once its ring is full, bk_step) */
		return;
	}
	if (s->xlen && e->playing) {
		ramp_to(&s->x, 1.0f, s->xlen);
	} else {
		s->x.v = s->x.tgt = 1.0f; /* a cut: completes at the block end */
		s->x.left = 0;
	}
}

/* Switch slot n to (j, k): a second voice now (admission), starting at master frame `at`
 * (at once when at <= M or stopped), crossfading over len frames.
 */
static bool sched_switch(struct eng *e, int n, int j, int k, int64_t at, uint32_t len,
			 uint8_t own, bool roll)
{
	struct eng_slot *s = &e->slot[n];

	if (s->vb >= 0 || (own != X_BAKE && bk_busy(e))) {
		return false;
	}
	/* the new voice's blocks a second: a lo-fi stem's are 2^sh fewer, as read_rate counts them */
	if (e->roll != ROLL_SKIP && /* (a skip's four take the old ones' place: counted whole in skip_take) */
	    !admit(e, -1, false, vrate(e->tl[j].inc_q, s->half) >> e->tl[j].song.stem[k].sh)) {
		nack(e, ENG_NK_READ);
		return false;
	}
	int m = voice_alloc(e, n, j, k);

	if (m < 0) {
		nack(e, ENG_NK_VOICE);
		return false;
	}
	s->vb = (int8_t)m;
	/* the CPU cap (queued: when it fires); a washed stem's move takes the ring down its ladder first */
	if (!(at > e->M && e->playing) && !(own == X_BAKE && !bk_ride(e) ? lad_fit(e, LAD_N - 1) : cpu_ok(e))) {
		voice_free(e, m);
		s->vb = -1;
		if (!(own == X_BAKE && e->gr.lad_wait)) { /* (the room is a fade away: bk_step tries again) */
			nack(e, ENG_NK_CPU);
		}
		return false;
	}
	tl_start(e, j, at > e->M ? at : e->M);
	if (e->lv.vn >= 0 && e->lv.to == n) {
		live_release(e); /* a stored source comes in: the live one fades */
	}
	s->x = (struct eng_ramp){0};
	s->xlen = len;
	s->xown = own;
	s->xroll = roll;
	e->voice[m].ipos = tl_pos(e, j, at);
	if (s->rev && own != X_BAKE) { /* into a reversed slot: read the way it will play (voice_start) */
		e->voice[m].dir = rev_len(e, &e->voice[m], (int64_t)((uint64_t)e->voice[m].ipos << 32)) ? -1 : 1;
	}
	if (at > e->M && e->playing && e->npend < ENG_PEND) {
		e->voice[m].hold = true;
		e->voice[m].start = at;
		pend_add(e, A_SWITCH, (int8_t)n, at, at);
	} else {
		voice_go(e, n);
	}
	return true;
}

/* Drop a switch that has not fired yet (its voice is freed). */
static void cancel_switch(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];

	if (s->vb >= 0 && e->voice[s->vb].hold) {
		voice_free(e, s->vb);
		s->vb = -1;
		s->xown = X_NONE;
		unqueue(e, A_SWITCH, n);
	}
}

static void lead_check(struct eng *e)
{
	int cnt[ENG_SONGS] = {0};

	for (int n = 0; n < ENG_SLOTS; n++) {
		int a = e->slot[n].vb >= 0 && !e->voice[e->slot[n].vb].hold ? e->slot[n].vb
									      : e->slot[n].va;

		if (a >= 0 && ++cnt[e->voice[a].tl] >= 3 && e->voice[a].tl != e->lead) {
			set_lead(e, e->voice[a].tl, true);
			return;
		}
	}
}

/* Next slot in the roll: role order of the cued song (rwd: the lead's), skipping slots
 * moved by hand in this mix-in, busy, or already there. -1 = done.
 */
static int roll_next(const struct eng *e)
{
	int src = e->rolldir > 0 && e->cue >= 0 ? e->cue : e->lead, j, k; /* a scene: the lead's */

	if (src < 0) {
		return -1;
	}
	uint8_t ro = e->tl[src].song.roll;

	for (int p = 0; p <= ENG_SLOTS; p++) {
		for (int n = 0; n < ENG_SLOTS; n++) {
			const struct eng_slot *s = &e->slot[n];
			int role = s->va >= 0 ? e->tl[e->voice[s->va].tl].song.stem[e->voice[s->va].stem].role
					      : n;

			if (p < ENG_SLOTS && role != (ro >> (2 * p) & 3)) {
				continue; /* p == 4: any slot whose role is not in the order */
			}
			if (!s->noroll && s->vb < 0 && target(e, n, e->rolldir, &j, &k)) {
				return n;
			}
		}
	}
	return -1;
}

static uint32_t beat_frames(const struct eng *e)
{
	return (uint32_t)(beat_or_nominal(e) >> 32);
}

/* A refused roll step (CPU, bandwidth): the same step again on the next bar (one asked ahead
 * of its bar: on that bar).
 */
static void roll_retry(struct eng *e, int64_t at, bool ahead)
{
	if (e->playing && e->beat_q && e->npend < ENG_PEND) {
		int64_t nx = ahead ? at : next_point(e, at, true);

		pend_add(e, A_ROLL, 0, nx, nx);
	} else {
		e->roll = ROLL_OFF;
	}
}

/* The next roll step: one slot switches at bar `at`, crossfade 1 beat (ROLL_ALL / ROLL_CUT:
 * every slot left at `at`, ROLL_CUT with no crossfade). ahead: asked a bar before its own, as the
 * step before it fires; refused then, it says nothing and is asked again on its bar, where a
 * refusal shows (once: its tries after that are silent).
 */
static void roll_step(struct eng *e, int64_t at, bool ahead)
{
	int n = roll_next(e), j, k;

	if (n < 0) {
		e->roll = ROLL_OFF; /* done */
		lead_check(e);
		return;
	}
	if (bk_move(e)) { /* a roll on its way waits for the wash's move: no refusal shown */
		roll_retry(e, at, false);
		return;
	}
	(void)target(e, n, e->rolldir, &j, &k);
	e->roll_shh = e->roll_again || ahead;
	bool ok = sched_switch(e, n, j, k, at, e->roll == ROLL_CUT ? 0 : beat_frames(e), X_AUTO, true);

	e->roll_shh = false;
	e->roll_again = !ok && !ahead;
	if (!ok) {
		roll_retry(e, at, ahead);
		return;
	}
	if (e->roll >= ROLL_ALL) {
		roll_step(e, at, ahead); /* the next slot on the same bar (at most 4 deep) */
	} else if (!e->voice[e->slot[n].vb].hold) { /* went at once (late window): queue the next */
		roll_step(e, next_point(e, at, true), true);
	}
}

/* A roll (or take all) continues: parked roll crossfades run on. */
static void roll_resume(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		if (s->vb >= 0 && s->xown == X_PARK && s->xroll) {
			s->xown = X_AUTO;
			ramp_to(&s->x, 1.0f, (uint32_t)((1.0f - s->x.v) * (float)s->xlen));
		}
	}
}

/* Rocker up during a roll: the roll pauses, its crossfades park (doubled slots). */
static void roll_pause(struct eng *e)
{
	e->roll = ROLL_OFF;
	unqueue(e, A_ROLL, -1);
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		if (s->vb >= 0 && s->xroll && e->voice[s->vb].hold) {
			cancel_switch(e, n);
		} else if (s->vb >= 0 && s->xroll && s->xown == X_AUTO) {
			ramp_hold(&s->x);
			s->xown = X_PARK;
		}
	}
}

static void roll_begin(struct eng *e, uint8_t mode)
{
	bool pending = false;

	if (bk_busy(e)) {
		return;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		pending |= e->slot[n].vb >= 0 && e->slot[n].xroll && e->voice[e->slot[n].vb].hold;
	}
	unqueue(e, A_ROLL, -1);
	e->roll = mode;
	e->roll_again = false;
	e->rolldir = e->mixdir;
	roll_resume(e);
	if (pending) {
		return; /* a step is already queued: it chains on */
	}
	if (!e->playing || !e->beat_q) { /* no bars: every slot at once (stopped: a cut) */
		int n;

		while ((n = roll_next(e)) >= 0) {
			int j, k;

			(void)target(e, n, e->rolldir, &j, &k);
			if (!sched_switch(e, n, j, k, e->M,
					  e->playing && e->roll != ROLL_CUT ? beat_frames(e) : 0, X_AUTO,
					  true)) {
				break;
			}
			if (!e->playing && !(e->rolldir > 0 && scene_cued(e))) { /* (a scene's end with it: scene_apply) */
				complete(e, n); /* no crossfade: the old voice makes room for the next slot */
			}
		}
		e->roll = ROLL_OFF;
		lead_check(e);
		return;
	}
	int64_t anchor;

	roll_step(e, snap_to(e, e->M, bar_org(e), bar_q(e), 0, &anchor), false);
}

/* The slots that change song in a skip land on it: the old voices go, the grid starts a bar at m
 * and the master takes the song's own tempo with them, so no voice is resampled and none crossfades.
 */
static void skip_land(struct eng *e, int64_t m)
{
	int j = -1;

	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		j = s->vb >= 0 && s->xroll && e->voice[s->vb].hold ? e->voice[s->vb].tl : j;
	}
	e->roll = ROLL_OFF;
	for (int n = 0; j >= 0 && n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		if (s->vb < 0 && s->va >= 0 && e->voice[s->va].tl != j) { /* a hand took one off it: none goes */
			for (int i = 0; i < ENG_SLOTS; i++) {
				cancel_switch(e, i);
			}
			nack(e, ENG_NK_STATE);
			return;
		}
	}
	if (j < 0) {
		return;
	}
	loop_off(e);
	e->g0_q = (int64_t)((uint64_t)m << 32);
	e->g0_k = 0;
	set_lead(e, j, false);
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->slot[n].vb >= 0) {
			unqueue(e, A_SWITCH, n);
			voice_go(e, n);
			complete(e, n);
		}
	}
}

/* Take all where the slot-a-bar way does not fit (two songs at different tempos: the stretched
 * voices and a crossfade are over the cap): the whole song at once from its cue, at its own tempo,
 * on the next bar at least a beat away (its blocks are read by then); stopped: now. false: not here
 * (a tempo that holds over the song's, a wash, a brake, a slot mid-switch), or it does not fit.
 */
static bool skip_take(struct eng *e)
{
	const uint16_t *cy = e->cfg.cost;
	uint64_t rate = 0, rq = (uint64_t)(ENG_RATE / ENG_BLOCK) << 16;
	int j = e->cue, cyc = 0, t, k[ENG_SLOTS];

	if (e->mixdir < 0 || j < 0 || scene_cued(e) || e->proj || e->tap_bpm || e->ck.on || e->spd_i ||
	    e->spd_turn || e->tape != TAPE_OFF || e->cfg.speed_q16 != 65536u ||
	    (bk_n(e) && (e->bk.st || e->bk.cur || e->bk.want)) || e->npend + ENG_SLOTS > ENG_PEND) {
		return false;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		if (s->noroll || s->vb >= 0 || !target(e, n, 1, &t, &k[n])) {
			return false;
		}
		rate += vrate((uint64_t)1 << (s->half ? 31 : 32), false);
		cyc += cy[s->half ? ENG_CY_RESAMPLE : ENG_CY_VOICE];
	}
	rq = rate < rq ? rate : rq;
	cyc += (int)((rq * e->cfg.rd_req_us + rate * e->cfg.rd_blk_us) * ENG_CPU_FRAME / 1000000u >> 16);
	if (rate * 10 > (uint64_t)e->capacity * 6 * 65536u ||
	    eng_fx_cycles(e) + cyc + cy[ENG_CY_OVERHEAD] > ENG_CPU_FRAME * e->cfg.budget_pct / 100) {
		return false;
	}
	int64_t at = e->M;
	bool on = e->playing;

	if (on) {
		at += e->beat_q ? beat_frames(e) : ENG_RATE / 4;
		at = e->beat_q ? next_point(e, at, true) : at;
	} else { /* the voices go first: their room is the new ones' */
		loop_off(e);
		e->g0_q = (int64_t)((uint64_t)at << 32);
		e->g0_k = 0;
		for (int n = 0; n < ENG_SLOTS; n++) {
			struct eng_slot *s = &e->slot[n];

			if (s->va >= 0) {
				s->ptl = e->voice[s->va].tl;
				s->pstem = e->voice[s->va].stem;
				voice_free(e, s->va);
				s->va = -1;
			}
		}
		set_lead(e, j, false);
	}
	e->tl[j].run = false; /* from its cue, wherever it was left */
	e->roll = ROLL_SKIP;
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (!sched_switch(e, n, j, k[n], at, 0, X_AUTO, true)) {
			for (int i = 0; on && i < ENG_SLOTS; i++) {
				cancel_switch(e, i);
			}
			e->roll = ROLL_OFF;
			return true; /* (said: its nack) */
		}
		if (!on) {
			complete(e, n);
		}
	}
	e->roll = on ? e->roll : ROLL_OFF;
	e->rolldir = 1;
	return true;
}

/* Take all: every slot rolls to where the rocker points, a slot a bar. Admitted whole first, as
 * a scene is: where all of them there, or the dearest crossfade on the way, do not fit the read
 * rate or the cap, the whole song comes at once (skip_take), or none goes.
 */
static void take_all(struct eng *e)
{
	int mask = 0, j, k;

	if (e->roll == ROLL_SKIP) {
		return; /* on its way to its bar */
	}

	for (int n = 0; n < ENG_SLOTS; n++) {
		mask |= !e->slot[n].noroll && e->slot[n].vb < 0 && target(e, n, e->mixdir, &j, &k) ? 1 << n : 0;
	}
	e->rolldir = e->mixdir;
	int why = scene_fits(e, mask);

	if (why && skip_take(e)) {
		return;
	}
	if (why) {
		e->refusals++;
		nack(e, why);
		return;
	}
	roll_begin(e, ROLL_TAKE);
}

/* Mix-in Track n tap: swap slot n at the next beat (crossfade 1 beat); again mid-fade =
 * park / resume.
 */
static void swap(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	int j, k;

	if (s->vb >= 0) {
		if (e->voice[s->vb].hold) {
			cancel_switch(e, n);
		} else if (s->xown == X_AUTO) {
			ramp_hold(&s->x);
			s->xown = X_PARK;
		} else {
			s->xown = X_AUTO;
			s->xroll = false;
			ramp_to(&s->x, 1.0f, (uint32_t)((1.0f - s->x.v) * (float)s->xlen));
		}
		return;
	}
	if (e->mixdir > 0 && e->lv.cued) {
		(void)eng_live_take(e, n);
		return;
	}
	if (e->mixdir > 0 && e->cue < 0 && !scene_cued(e)) {
		nack(e, ENG_NK_SONG); /* the cued song is missing (or still loading) */
		return;
	}
	if (!target(e, n, e->mixdir, &j, &k)) {
		return;
	}
	int64_t anchor, at = e->beat_q && e->playing ? snap_to(e, e->M, e->g0_q, e->beat_q, 0, &anchor)
						     : e->M;

	(void)sched_switch(e, n, j, k, at, beat_frames(e), X_AUTO, false);
}

/* A switch is complete: the incoming voice plays alone, the old source is remembered. */
static void complete(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];

	if (s->va >= 0) {
		s->ptl = e->voice[s->va].tl;
		s->pstem = e->voice[s->va].stem;
	}
	voice_free(e, s->va);
	s->va = s->vb;
	s->vb = -1;
	s->x = (struct eng_ramp){0};
	s->xown = X_NONE;
	s->xroll = false;
	s->xwait = true;
	e->switches++;
	gc(e);
}

/* Mix-in fader n: absolute crossfade with entry pickup by crossing the stored value. */
static void mix_fader(struct eng *e, int n, uint16_t prev, uint16_t val)
{
	struct eng_slot *s = &e->slot[n];
	int j, k;

	if (s->xdead || s->xown == X_BAKE) {
		return;
	}
	if (s->xwait) {
		float p = s->x.v * 1023.0f;

		if (!(((float)prev <= p && (float)val >= p) || ((float)prev >= p && (float)val <= p))) {
			return;
		}
		s->xwait = false;
	}
	if (s->vb >= 0 && e->voice[s->vb].hold) {
		cancel_switch(e, n); /* the fader takes the slot off the roll queue */
	}
	if (s->vb < 0) {
		if (val == 0) {
			return;
		}
		if (e->mixdir > 0 && e->cue < 0 && !scene_cued(e)) {
			nack(e, ENG_NK_SONG);
			s->xdead = true;
			return;
		}
		if (!target(e, n, e->mixdir, &j, &k)) {
			return;
		}
		if (!sched_switch(e, n, j, k, e->M, 0, X_FADER, false)) {
			s->xdead = true; /* refused: inert until the next mix-in entry */
			return;
		}
	}
	s->xown = X_FADER;
	s->xroll = false;
	ramp_to(&s->x, (float)val / 1023.0f, ENG_BLOCK);
}

/* Per block end: crossfades that reached 1 complete; a fader back at 0 frees its voice. */
static void xdone(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		if (s->vb < 0 || e->voice[s->vb].hold || s->x.left) {
			continue;
		}
		if (s->x.v >= 1.0f && s->xown == X_BAKE) { /* the stem is at its new level: no switch (the source is the same) */
			voice_free(e, s->va);
			s->va = s->vb;
			s->vb = -1;
			s->x = (struct eng_ramp){0};
			s->xown = X_NONE;
		} else if (s->x.v >= 1.0f) {
			complete(e, n);
		} else if (s->x.v <= 0.0f && s->xown == X_FADER) {
			voice_free(e, s->vb);
			s->vb = -1;
			s->xown = X_NONE;
			gc(e);
		}
	}
}

/* ---- set list, cue ---- */

static void cue_step(struct eng *e, int d)
{
	int i = (int)e->cue_idx + d;

	bool live = e->lv.cued;

	if (live) { /* the live entry sits before the first item */
		if (e->nitems && d > 0) {
			e->lv.cued = false;
			e->show_cue = e->blk + CUE_SHOW;
		} else if (!e->nitems) {
			nack(e, ENG_NK_EMPTY);
		}
		if (d > 0 || !e->nitems) {
			return;
		}
		i = e->nitems; /* vol-: around to the last item */
	}
	while (i >= 0 && i < e->nitems && e->items[i].kind == ENG_IT_NONE) {
		i += d; /* separators, jams (not played yet), songs that are gone */
	}
	/* past an end: around to the other end (vol- past the first: `live` first, if open) */
	if (e->nitems && (i >= e->nitems || (i < 0 && (live || !e->lv.armed)))) {
		i = d > 0 ? 0 : e->nitems - 1;
		while (i >= 0 && i < e->nitems && e->items[i].kind == ENG_IT_NONE) {
			i += d;
		}
		if (i == (int)e->cue_idx && !live) {
			i = e->nitems; /* the only entry: nothing else to cue */
		}
	}
	if (live && i >= 0 && i < e->nitems) {
		e->lv.cued = false;
	}
	if ((!e->nitems || i < 0) && d < 0 && e->lv.armed) {
		e->lv.cued = true; /* "usb 1-2": the app receives the stream from here (ENG_CY_USB) */
		if (!cpu_ok(e)) {
			e->lv.cued = false;
			e->refusals++;
			nack(e, ENG_NK_CPU);
			return;
		}
		e->show_cue = e->blk + CUE_SHOW;
		return;
	}
	if (!e->nitems || i < 0 || i >= e->nitems) {
		nack(e, ENG_NK_EMPTY);
		return;
	}
	e->cue_idx = (uint16_t)i;
	e->show_cue = e->blk + CUE_SHOW;
	if (e->items[i].kind == ENG_IT_SCENE || e->items[i].kind == ENG_IT_JAM) {
		/* a jam's start state is a scene block (its block 1): its songs load the same way */
		e->cue = -1;
		e->hdr_want = -1;
		if (e->scn.item != i || e->scn.st == 3) { /* read it (and its songs' headers) */
			e->scn = (struct eng_scene){.item = (int16_t)i, .st = 1};
		}
		gc(e);
		return;
	}
	int j = tl_find(e, e->items[i].lba);

	e->cue = (int8_t)j;
	e->hdr_want = j >= 0 ? -1 : i;
	gc(e);
}

/* ---- scenes ---- */

/* The cued scene's reads at header priority: its block, then its songs' headers. */
static bool scene_sched(struct eng *e)
{
	struct eng_scene *c = &e->scn;
	int n = 0;

	if (c->st == 1) {
		e->rd.item = c->item;
		e->rd.busy = true;
		e->rd.voice = RD_HDR;
		e->rd.n = 1;
		e->port.read(e->port.ctx, e->items[c->item].lba + (e->items[c->item].kind == ENG_IT_JAM),
			     1, &e->rbuf[0][0]);
		return true;
	}
	while (c->st == 2 && n < ENG_SLOTS && c->s[n].tl != -2) {
		n++;
	}
	if (c->st != 2 || n == ENG_SLOTS) {
		return false;
	}
	e->rd.item = -2 - n;
	e->rd.busy = true;
	e->rd.voice = RD_HDR;
	e->rd.n = 1;
	e->port.read(e->port.ctx, c->s[n].lba, 1, &e->rbuf[0][0]);
	return true;
}

static void scene_done(struct eng *e, int32_t i, bool ok)
{
	struct eng_scene *c = &e->scn;
	const uint8_t *b = e->rbuf[0];

	if (i != c->item || c->st != 1) {
		return;
	}
	if (!ok || memcmp(b, e->items[i].kind == ENG_IT_JAM ? ENG_JST_MAGIC : "SP1LSCN1", 8) ||
	    rd32(b + 508) != eng_crc32(b, 508)) {
		c->st = 3;
		nack(e, ENG_NK_SONG);
		return;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		const uint8_t *p = b + 8 + 16 * n;

		c->s[n].uid = rd32(p);
		c->s[n].lba = rd32(p + 4);
		c->s[n].blocks = rd32(p + 8);
		c->s[n].stem = p[12] & 3u;
		c->s[n].flags = p[13];
		c->s[n].mac = p[14];
		c->s[n].tl = p[13] & ENG_SF_KEEP ? -1 : !c->s[n].blocks ? -3 : -2;
	}
	c->bpm = rd32(b + 72);
	c->lead = b[76];
	c->loop = b[77];
	c->lmask = b[78] & 15u;
	memcpy(c->chain, b + 80, sizeof(c->chain));
	memcpy(c->lane, b + 272, sizeof(c->lane));
	c->pend = 0;
	c->st = 2;
}

/* A scene song's header: its uid (the header's crc32) must match, else the slot is empty. */
static void scene_hdr(struct eng *e, int n, bool ok)
{
	struct eng_scene *c = &e->scn;
	struct eng_song s;
	int j = -1;

	if (c->st != 2 || n >= ENG_SLOTS || c->s[n].tl != -2) {
		return; /* another scene meanwhile */
	}
	if (ok && eng_uid_ok(c->s[n].uid, e->rbuf[0]) &&
	    eng_song_parse(e->rbuf[0], c->s[n].lba, c->s[n].blocks, &s) == 0 &&
	    s.stem[c->s[n].stem].blocks) {
		j = tl_find(e, c->s[n].lba); /* playing already: the same timeline */
		j = j >= 0 ? j : tl_add(e, &s);
	}
	c->s[n].tl = (int8_t)(j >= 0 ? j : -3);
}

/* Where slot n goes for the cued scene: false = it stays (keep, empty, already there). */
static bool scene_src(const struct eng *e, int n, int *j, int *k)
{
	const struct eng_scene *c = &e->scn;
	const struct eng_slot *s = &e->slot[n];

	if (c->s[n].tl < 0) {
		return false;
	}
	*j = c->s[n].tl;
	*k = c->s[n].stem;
	return s->va < 0 || e->voice[s->va].tl != *j || e->voice[s->va].stem != *k;
}

/* The cued item is a loaded scene. */
static bool scene_cued(const struct eng *e)
{
	return e->nitems && e->items[e->cue_idx].kind == ENG_IT_SCENE && e->scn.st == 2 &&
	       e->scn.item == e->cue_idx;
}

/* A scene's end state (every slot on its source, the kept ones as they are) plus the dearest
 * single crossfade of its roll fit the read rate and the CPU cap (the cost table's model).
 * mask >= 0: not the scene but these slots on where the roll takes them (take all), a slot a bar.
 */
/* 0 = it fits, else which rule refuses it (ENG_NK_READ, ENG_NK_CPU). */
static int scene_fits_at(struct eng *e, int mask)
{
	const uint16_t *cy = e->cfg.cost;
	uint64_t rate = 0, xr = 0, rq = (uint64_t)(ENG_RATE / ENG_BLOCK) << 16;
	int cyc = 0, xc = 0, j, k;

	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		bool sw = mask < 0 ? scene_src(e, n, &j, &k) : (mask >> n & 1) && target(e, n, e->rolldir, &j, &k);
		bool half = s->half;
		uint64_t inc, old = s->va >= 0 ? inc_cnt(e, e->voice[s->va].tl) : 0;

		if (sw) {
			inc = inc_cnt(e, j);
			half = mask < 0 ? (e->scn.s[n].flags & ENG_SF_HALF) != 0 : half;
		} else if (s->va >= 0) {
			inc = old;
		} else {
			continue;
		}
		inc = half ? inc >> 1 : inc;
		int vc = inc == (uint64_t)1 << 32 ? cy[ENG_CY_VOICE] : cy[ENG_CY_RESAMPLE];

		rate += vrate(inc, false);
		cyc += vc;
		if (sw && s->va >= 0) { /* its step: both voices crossfading */
			uint64_t o = s->half ? old >> 1 : old;
			int oc = o == (uint64_t)1 << 32 ? cy[ENG_CY_VOICE] : cy[ENG_CY_RESAMPLE];
			int x = oc + 2 * (cy[ENG_CY_XFADE] - cy[ENG_CY_VOICE]);

			if (mask < 0 && e->cfg.scene_take) { /* every step on one bar: the old voices together */
				xr += vrate(o, false);
				xc += e->cfg.scene_take == 1 ? x : 0; /* a cut: no crossfade */
				continue;
			}
			xr = vrate(o, false) > xr ? vrate(o, false) : xr;
			xc = x > xc ? x : xc;
		}
	}
	rate += xr;
	rq = rate < rq ? rate : rq;
	int rc = (int)((rq * e->cfg.rd_req_us + rate * e->cfg.rd_blk_us) * ENG_CPU_FRAME / 1000000u >> 16);
	int budget = ENG_CPU_FRAME * e->cfg.budget_pct / 100 - cy[ENG_CY_OVERHEAD] - rc - cyc - xc;

	if (rate * 10 > (uint64_t)e->capacity * 6 * 65536u) {
		return ENG_NK_READ;
	}
	if (eng_fx_cycles(e) > budget) {
		nk_over(e, eng_fx_cycles(e) - budget);
		return ENG_NK_CPU;
	}
	return 0;
}

/* ... as it is, and with a tempo step on its way where it lands too (the first that refuses). */
static int scene_fits(struct eng *e, int mask)
{
	int why = scene_fits_at(e, mask);

	e->land = e->bpm_steps != 0;
	why = !why && e->land ? scene_fits_at(e, mask) : why;
	e->land = false;
	return why;
}

/* Take all on a cued scene: its slots roll to their sources from the next bar, one a bar in
 * the lead's roll order (the set's transition: all on that bar, or all cut on it; stopped: all
 * at once), each with its reverse / half speed when its
 * switch fires, its chain and macro once the new stem takes the slot; the rest of the scene
 * at the first bar (scene_apply). Admitted whole (scene_fits): refused, nothing changes.
 */
static int scene_take(struct eng *e)
{
	struct eng_scene *c = &e->scn;
	int j, k;
	/* queue room: its switches (one at a time, or all 4 on the bar) and the scene's bar */
	bool ok = scene_cued(e) && e->npend + (e->cfg.scene_take ? ENG_SLOTS + 1 : 2) <= ENG_PEND;
	int64_t at = e->M, anchor;

	for (int n = 0; ok && n < ENG_SLOTS; n++) {
		ok = c->s[n].tl != -2 && e->slot[n].vb < 0; /* loading, or a slot mid-switch */
	}
	int why = !scene_cued(e) ? ENG_NK_SONG : !ok ? ENG_NK_STATE : scene_fits(e, -1);

	if (why) {
		return why;
	}
	c->fire = c->pend = 0;
	for (int n = 0; n < ENG_SLOTS; n++) {
		c->fire |= scene_src(e, n, &j, &k) ? (uint8_t)(1u << n) : 0u;
	}
	if (e->playing && e->beat_q) {
		at = snap_to(e, e->M, bar_org(e), bar_q(e), 0, &anchor);
	}
	roll_begin(e, (uint8_t)(ROLL_TAKE + e->cfg.scene_take));
	if (at > e->M && e->playing) {
		pend_add(e, A_SCENE, 0, at, at);
	} else {
		scene_apply(e, e->M, 0);
	}
	return 0;
}

/* Slot n's scene switch fires: its reverse / half speed (as a drop), its lead; its chain and
 * macro wait for the new stem.
 */
static void scene_fire(struct eng *e, int n)
{
	struct eng_scene *c = &e->scn;
	struct eng_slot *s = &e->slot[n];
	uint8_t f = c->s[n].flags;

	c->fire &= (uint8_t)~(1u << n);
	c->pend |= (uint8_t)(1u << n);
	s->prev = !!(f & ENG_SF_REV) != s->rev;
	s->phalf = !!(f & ENG_SF_HALF) != s->half;
	drop(e, n);
	if (c->lead == n) {
		set_lead(e, c->s[n].tl, true);
	}
}

/* A slot the scene leaves on its stem: its chain override and macro position now. */
static void scene_slot(struct eng *e, int n)
{
	if (e->scn.s[n].flags & ENG_SF_CHAIN) {
		eng_chain_set(e, n, e->scn.chain[n]);
	}
	ramp_to(&e->slot[n].mac, (float)e->scn.s[n].mac * (1.0f / 255.0f), beat_frames(e));
}

/* The scene's state at its first bar: a slot already on its stem takes its reverse / half
 * speed, chain and macro now, an empty one keeps what plays (stopped: the switches made at once fire
 * here); the master loop, bpm (none under a project tempo), lead, lane overrides. Never a
 * volume.
 */
static void scene_apply(struct eng *e, int64_t anchor, int off)
{
	struct eng_scene *c = &e->scn;

	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		uint8_t f = c->s[n].flags;

		if (c->fire >> n & 1u) {
			if (s->vb >= 0 && !e->voice[s->vb].hold) {
				scene_fire(e, n); /* went at once (stopped) */
			}
			continue; /* else when its roll step fires */
		}
		if (f & ENG_SF_KEEP || c->s[n].tl == -3) {
			continue; /* kept; empty, or its song is gone: keeps what plays */
		}
		if (!(c->pend >> n & 1u)) { /* (a slot whose switch fired on this bar has them: scene_fire; a reverse refused there is not asked twice) */
			s->prev = !!(f & ENG_SF_REV) != s->rev;
			s->phalf = !!(f & ENG_SF_HALF) != s->half;
			drop(e, n);
		}
		scene_slot(e, n);
		if (c->lead == n) {
			set_lead(e, c->s[n].tl, true);
		}
	}
	if (c->loop == 1) {
		loop_off(e);
	} else if (c->loop >= 2) {
		int ex = (int)c->loop - 7, mx = loop_emax(e);

		e->loop_e = (int8_t)(ex < -5 ? -5 : ex > mx ? mx : ex);
		act(e, A_LOOP, 0, anchor, off);
	}
	if (c->bpm && !e->proj && !e->ck.on && e->lead >= 0) { /* a MIDI clock holds over it */
		e->tap_bpm = c->bpm; /* holds over the lead's, like a tap */
		set_lead(e, e->lead, true);
	}
	for (int i = 0; i < ENG_LANES; i++) {
		if (c->lmask >> i & 1u) {
			lane_load(e, i, c->lane[i]);
		}
	}
}

/* ---- brake ---- */

/* Tape stop / start time, frames: a beat x 2^(knob / 64 - 1), 1/2 beat .. ~8 beats. */
static uint32_t tape_time(const struct eng *e, uint8_t k)
{
	return (uint32_t)((float)beat_frames(e) * fx_exp2((float)k / 64.0f - 1.0f));
}

/* The brake works on the whole mix, on the master bus (CONTRACTS: the tuning record's
 * brake_style; README "Brake"): the speed curve tape_v (1 -> 0 held, back to 1 at the release)
 * drives one of
 *   tape   the mix slows to a stop: its blocks are rendered at the source rate (voices detach
 *          from their timelines and run at 1.0x, so a slowing brake renders fewer of them) and
 *          resampled once, linear between frames (the slowdown masks it); it lands on the
 *          timelines as before (each voice fades in at its timeline's frame).
 *   crush  the mix keeps time; its bits and rate fall with the speed, down to nothing.
 *   wash   the mix keeps time; it washes out into grains of its last 100-300 ms (granular's
 *          window as a 24 kHz mono line), their feedback rising, then fades to nothing.
 *          With granular engaged (its window taken) the wash plays as crush.
 * Each style is admitted like a latch at its own cost (ENG_CY_BTAPE + style); refused (a nack),
 * nothing moves.
 */
static bool win_busy(const struct eng *e);

static void tape_on(struct eng *e)
{
	uint8_t was = e->tape, st = e->brk.st;

	if (!e->playing) {
		return;
	}
	if (was == TAPE_OFF) {
		st = e->cfg.brake < ENG_BRAKE_N ? e->cfg.brake : ENG_BRAKE_TAPE;
		if (st == ENG_BRAKE_WASH && (e->fx[ENG_FX_GRAIN].tgt >= 0 ||
					     e->cfg.pads == ENG_PAD_GRAIN)) {
			st = ENG_BRAKE_CRUSH; /* granular holds the window */
		}
	}
	e->tape = TAPE_BRAKE;
	uint8_t old = e->brk.st;

	e->brk.st = st;
	if (!cpu_ok(e)) {
		e->tape = was;
		e->brk.st = old;
		nack(e, ENG_NK_CPU);
		return;
	}
	if (was == TAPE_OFF) {
		e->brk.k = ENG_BLOCK; /* tape: the first output frame renders a source block */
		e->brk.frac = 0;
		e->brk.fade = false;
		e->brk.cn = 0;
		e->brk.lp = 0.0f;
		if (st == ENG_BRAKE_WASH) { /* its line starts empty */
			e->line.w = 0;
			e->line.fill = 0;
		}
		memset(e->brk.ga, 0, sizeof(e->brk.ga));
		memset(e->brk.gl, 0, sizeof(e->brk.gl));
	}
	for (int n = 0; st == ENG_BRAKE_TAPE && n < ENG_VOICES; n++) {
		if (e->voice[n].tl >= 0 && !e->voice[n].hold) {
			e->voice[n].det = true;
		}
	}
	e->tape_t = 0;
	e->tape_T = tape_time(e, e->tape_k[0]);
	e->tape_v0 = e->tape_v;
	br_clear(e);
}

static void tape_off(struct eng *e)
{
	if (e->tape == TAPE_BRAKE) {
		e->tape = TAPE_START; /* tape start: the mirror ramp (default half a beat) */
		e->tape_t = 0;
		e->tape_T = tape_time(e, e->tape_k[1]);
		e->tape_v0 = e->tape_v;
	}
}

/* Voices rejoin the clock: aligned ones at their timeline, the rest where they are. */
static void tape_land(struct eng *e)
{
	for (int n = 0; n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		if (v->tl < 0 || !v->det) {
			continue;
		}
		v->det = false;
		if (v->rj) { /* un-reversed and not back yet: it lands on its song */
			v->rj = 0;
			v->rl = 0;
		}
		int8_t dir = vslot(e, v)->rev ? -1 : 1;

		if (v->bk & BK_FROZEN) {
			frz_off(e, v);
		}
		if (aligned(e, n)) {
			v->dir = dir;
			v->under = true; /* fade in from the landing */
			v->uf = 0.0f;
			if (!reprime(e, v, e->tl[v->tl].S, tl_frac(&e->tl[v->tl]))) {
				v->fill = true;
			}
		} else if (v->dir != dir) {
			turn(e, v, dir);
		}
	}
	e->tape = TAPE_OFF;
	e->tape_v = 1.0f;
	e->brk.fade = false;
}

/* Per block: the speed; tape: voices that started meanwhile detach too, the block before the
 * landing fades out (on the bus).
 */
static void tape_step(struct eng *e)
{
	if (e->tape == TAPE_OFF) {
		return;
	}
	float f = clampf((float)e->tape_t / (float)(e->tape_T ? e->tape_T : 1), 0.0f, 1.0f);
	float c = 1.0f + 2.0f * (float)e->tape_k[2] / 255.0f; /* curve exponent 1 .. 3 */
	bool land = false;

	switch (e->tape) {
	case TAPE_BRAKE: /* r(t) = r0 (1 - t / T)^c */
		e->tape_v = e->tape_v0 * fx_pow(1.0f - f, c);
		break;
	default: /* TAPE_START */
		e->tape_v = e->tape_v0 + (1.0f - e->tape_v0) * fx_pow(f, c);
		land = e->tape_t >= e->tape_T;
		e->brk.fade = e->tape_t + ENG_BLOCK >= e->tape_T;
		break;
	}
	e->tape_t += ENG_BLOCK;
	if (land) {
		tape_land(e);
		return;
	}
	for (int n = 0; e->brk.st == ENG_BRAKE_TAPE && n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		v->det |= v->tl >= 0 && !v->hold;
	}
}

/* The wash's line: granular's window as a mono mu-law line at 24 kHz (a stored sample = 2
 * frames, 24,576 of them: 1.02 s), written by the wash from its start (wash_run).
 */
#define ECHO_LINE FX_GRAIN_LEN

/* The granular mode's rolling window while granular is off: the mix, as granular writes it. */
static void gr_roll(struct eng *e, const float *L, const float *R)
{
	if (e->cfg.pads == ENG_PAD_GRAIN && e->fx[ENG_FX_GRAIN].tgt < 0 && e->playing && !bk_n(e)) {
		if (e->line.fill) { /* a wash's line was here: the window starts clean */
			fx_grain_reset(&e->grain);
			e->line.fill = 0;
		}
		fx_grain_write(&e->grain, L, R, ENG_BLOCK >> e->hs);
	}
}

/* The tap window (triple taps): the note value nearest 250 ms at the master tempo (the fixed
 * 250 ms without one), never longer than the master loop. Blocks.
 */
static uint32_t tap_win(const struct eng *e)
{
	uint64_t w = 12000;

	if (e->beat_q) {
		uint64_t b = e->beat_q >> 32, best = b;

		for (int k = -4; k <= 3; k++) {
			uint64_t c = k < 0 ? b >> -k : b << k;
			uint64_t dc = c > w ? c - w : w - c, db = best > w ? best - w : w - best;

			best = dc < db ? c : best;
		}
		w = best;
	}
	if (e->loop_on) {
		uint64_t b = beat_or_nominal(e), len = (e->loop_e >= 0 ? b << e->loop_e : b >> -e->loop_e) >> 32;

		w = len < w ? len : w;
	}
	return (uint32_t)(w / ENG_BLOCK);
}

/* An action on the next beat (now without a tempo or stopped). */
static void on_beat(struct eng *e, uint8_t a, int8_t arg)
{
	if (!e->playing || !e->beat_q || e->npend == ENG_PEND) {
		act(e, a, arg, e->M, 0);
		return;
	}
	int64_t at = next_point(e, e->M, false);

	pend_add(e, a, arg, at, e->M);
	e->rejoin = a == A_RESET || (a == A_SPEED && !arg) ? at : e->rejoin;
}

/* ---- beat repeat: a slot's voice loops a window from a grid point ---- */

#define BR_EDGE 48.0f /* song frames faded at each wrap (1 ms) */

static void br_clear(struct eng *e)
{
	if (e->brp.v >= 0) {
		e->voice[e->brp.v].br = false;
	}
	e->brp.slot = e->brp.v = -1;
	e->brp.stop = e->brp.retrig = false;
}

/* The voice goes back to its timeline (fading in, as after a brake). */
static void br_rejoin(struct eng *e)
{
	struct eng_voice *v = &e->voice[e->brp.v];

	v->br = false;
	if (v->tl >= 0 && !v->det && !v->hold) {
		v->under = true;
		v->uf = 0.0f;
		if (!reprime(e, v, e->tl[v->tl].S, tl_frac(&e->tl[v->tl]))) {
			v->fill = true;
		}
	}
	br_clear(e);
}

/* Length knob: a beat x 2^ex, 1/32 .. 1/2 beat; repeats knob: 1 .. 16, the top = until
 * released.
 */
static int br_ex(float k)
{
	int x = (int)(4.0f * k + 0.5f) - 5;

	return x < -5 ? -5 : x > -1 ? -1 : x;
}

static uint8_t br_max(float k)
{
	return k >= 0.999f ? 0 : (uint8_t)(1 + (int)(k * 15.0f));
}

/* Start on slot n where its voice is now (continuous: no fade on the first pass). */
static bool br_start(struct eng *e, int n, int ex, uint8_t max, bool half)
{
	const struct eng_slot *s = &e->slot[n];

	if (!e->playing || s->va < 0 || s->vb >= 0 || e->brp.v >= 0) {
		return false;
	}
	struct eng_voice *v = &e->voice[s->va];
	const struct eng_tl *t = &e->tl[v->tl];
	int64_t len = loop_len(e, t, ex - half);

	if (v->hold || v->det || v->under || v->dir < 0 || len < 4 * (int64_t)BR_EDGE ||
	    v->ipos + len > (int64_t)v->frames) {
		return false;
	}
	e->brp.slot = (int8_t)n;
	e->brp.v = s->va;
	e->brp.n = 0;
	e->brp.max = max;
	e->brp.half = half;
	e->brp.la = v->ipos;
	e->brp.lz = v->ipos + len;
	e->brp.g = e->brp.sp = 1.0f;
	e->brp.fin = false;
	e->brp.stop = e->brp.retrig = false;
	v->br = true;
	return true;
}

/* Release: the voice fades out over a block, then rejoins its timeline (br_step). */
static void br_end(struct eng *e)
{
	if (e->brp.slot < 0 || e->brp.stop) {
		return;
	}
	struct eng_voice *v = &e->voice[e->brp.v];

	if (!v->under) {
		v->ufd = -1.0f / ENG_BLOCK;
	}
	e->brp.stop = true;
}

/* Timeline j's S at the voice's current sample of the segment: render_seg runs the voices
 * of a segment before its timeline steps, so step a copy up to that sample.
 */
static int64_t seg_S(const struct eng *e, int j)
{
	const struct eng_tl *t = &e->tl[j];
	int64_t S = t->S;
	uint32_t sf = t->sfrac;

	if (!t->used || !t->run) {
		return S;
	}
	for (int i = e->seg_s0; i < e->seg_i; i++) {
		if (e->playing && e->M + ((int64_t)i << e->hs) < t->run_at) {
			continue;
		}
		uint64_t acc = (uint64_t)sf + e->tinc[j];

		sf = (uint32_t)acc;
		S += (int64_t)(acc >> 32);
		if (e->loop_on && t->lp && S >= t->lz) {
			S -= t->lz - t->la;
		}
	}
	return S;
}

/* The end of a repeat: back to the window start (or the playhead, a retrigger), with the
 * next repeat's gain, speed and length.
 */
static void br_wrap(struct eng *e, struct eng_voice *v)
{
	const struct eng_tl *t = &e->tl[v->tl];
	const float *k = e->fx[ENG_FX_BREP].k;
	int64_t over = v->ipos - e->brp.lz;

	if (e->brp.slot < 0) { /* a bake's freeze: the window again, as it is */
		(void)reprime(e, v, e->brp.la + (over < e->brp.lz - e->brp.la ? over : 0), v->frac);
		return;
	}
	if (e->brp.retrig) {
		e->brp.la = seg_S(e, v->tl);
		e->brp.n = 0;
		e->brp.g = e->brp.sp = 1.0f;
		e->brp.retrig = false;
	} else {
		e->brp.n += e->brp.n < 255;
		e->brp.g *= 1.0f - 0.7f * k[1];  /* decay per repeat */
		e->brp.sp *= 1.0f - 0.06f * k[2]; /* pitch step: speed x 0.94^n at full */
	}
	int64_t len = loop_len(e, t, br_ex(k[0]) - e->brp.half);

	e->brp.lz = e->brp.la + len;
	if (e->brp.lz > tl_end(t)) {
		e->brp.lz = tl_end(t);
	}
	e->brp.fin = true;
	(void)reprime(e, v, e->brp.la + (over < len ? over : 0), v->frac);
	if (e->brp.max && e->brp.n >= e->brp.max) {
		br_end(e);
	}
}

/* Per block: a release that has faded rejoins; a voice taken by something else lets go. */
static void br_step(struct eng *e)
{
	if (e->brp.slot < 0) {
		return;
	}
	const struct eng_voice *v = &e->voice[e->brp.v];
	const struct eng_slot *s = &e->slot[e->brp.slot];

	if (!e->playing || (e->brp.stop && (v->uf <= 0.0f || v->under))) {
		br_rejoin(e);
	} else if (!v->br || v->tl < 0 || s->va != e->brp.v || s->vb >= 0 || v->det) {
		br_clear(e);
	}
}

/* The gain of a repeating voice: decay^n, and 1 ms fades at each wrap. */
static float br_gain(const struct eng *e, const struct eng_voice *v)
{
	float p = (float)(v->ipos - e->brp.la) + (float)v->frac * (1.0f / 4294967296.0f);
	/* a bake's freeze: two voices half a window apart, each fading over half of it (their sum holds) */
	float edge = e->brp.slot < 0 ? 0.5f * (float)(e->brp.lz - e->brp.la) : BR_EDGE;
	float a = ((float)(e->brp.lz - e->brp.la) - p) / edge, b = e->brp.fin ? p / edge : 1.0f;

	return e->brp.g * clampf(a < b ? a : b, 0.0f, 1.0f);
}

/* ---- transport, loop ---- */

static void reprime_aligned(struct eng *e, int j)
{
	for (int n = 0; n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		if (v->tl == j && !v->hold && aligned(e, n)) {
			(void)reprime(e, v, e->tl[j].S, tl_frac(&e->tl[j]));
		}
	}
}

static void bk_place(struct eng *e);

static void transport(struct eng *e, bool on)
{
	if (on == e->playing) {
		return;
	}
	if (on && bk_n(e) && !e->bk.st && e->bk.want != e->bk.cur) {
		bk_place(e); /* the wash's level the fader has now, not the one it rested on */
	}
	e->playing = on;
	ramp_to(&e->tg, on ? 1.0f : 0.0f, ENG_BLOCK);
	if (on && !e->started && e->lead >= 0) {
		/* master frame 0 = the lead's timeline here: grid origin = the downbeat's phase */
		const struct eng_tl *t = &e->tl[e->lead];

		e->started = true;
		e->M = 0;
		e->g0_k = 0;
		if (e->beat_q) {
			int64_t d = (tl_in(t, t->song.downbeat) - t->S) * 65536 /
				    (int64_t)(t->inc_q >> 16);
			int64_t x = (int64_t)((uint64_t)(d < 0 ? -d : d) << 32) % (int64_t)e->beat_q;

			e->g0_q = d < 0 && x ? (int64_t)e->beat_q - x : x;
		}
	}
	if (!on) {
		for (int n = 0; n < ENG_SLOTS; n++) {
			cancel_switch(e, n);
		}
		e->npend = 0;
		e->rejoin = 0;
		e->roll = ROLL_OFF;
		if (e->bpm_steps) { /* a glide in progress lands at once */
			e->bpm_steps = 0;
			e->bpm = e->bpm_tgt;
			spd_land(e);
			retempo(e);
		}
		if (e->tape != TAPE_OFF) {
			tape_land(e);
		}
	}
	if (e->port.playing) {
		e->port.playing(e->port.ctx, on);
	}
}

static void loop_off(struct eng *e)
{
	e->loop_on = false;
	e->loop_latch = false;
	for (int j = 0; j < ENG_SONGS; j++) {
		e->tl[j].lp = false;
	}
}

/* Apply a trigger action at the current sample (M = e->M + off). */
static void act(struct eng *e, uint8_t a, int8_t arg, int64_t anchor, int off)
{
	int64_t m = e->M + off;

	if (a == A_BREP) { /* a macro's beat repeat, on its grid point */
		const struct eng_inst *x = &e->fx[ENG_FX_BREP];

		if (x->tgt == arg && x->on && !br_start(e, arg, br_ex(x->k[0]), br_max(x->k[8]), false)) {
			nack(e, ENG_NK_STATE);
		}
		return;
	}
	if (a == A_CHORD) {
		chord_strike(e, arg, off);
		return;
	}
	if (a == A_SCENE) { /* after its slots' switches (queued first, same frame) */
		scene_apply(e, anchor, off);
		return;
	}
	if (a == A_STRUM) {
		chord_strum(e, arg, off);
		return;
	}
	if (a == A_ROLL) { /* a refused roll step's retry, on its bar */
		if (e->roll != ROLL_OFF) {
			roll_step(e, m, false);
		}
		return;
	}
	if (a == A_SWITCH) {
		struct eng_slot *s = &e->slot[arg];

		if (e->roll == ROLL_SKIP && s->xroll) {
			skip_land(e, m);
			return;
		}
		if (s->vb >= 0 && e->voice[s->vb].hold) {
			bool ok, roll = s->xroll;

			e->voice[s->vb].hold = false; /* the CPU cap, with the voices sounding now */
			ok = cpu_ok(e);
			e->voice[s->vb].hold = true;
			if (!ok) {
				cancel_switch(e, arg);
				e->roll_shh = roll && e->roll_again;
				nack(e, ENG_NK_CPU);
				e->roll_shh = false;
				if (roll && e->roll != ROLL_OFF) {
					e->roll_again = true;
					roll_retry(e, m, false);
				}
				return;
			}
			voice_go(e, arg);
			if (e->scn.fire >> arg & 1u && e->voice[s->vb].tl == e->scn.s[arg].tl) {
				scene_fire(e, arg); /* a scene's slot: its speed, direction, lead */
			}
			if (s->xroll && e->roll != ROLL_OFF) {
				roll_step(e, next_point(e, m, true), true); /* the next step a bar on */
			}
		}
		return;
	}
	if (a == A_SPEED || a == A_RESET) { /* every slot: half (arg) / full speed; the reset */
		e->rejoin = 0;
		if (a == A_RESET) {
			struct eng_inst *x = &e->fx[ENG_FX_GRAIN];

			unqueue(e, A_LOOP, -1);
			loop_off(e);
			if (e->tape != TAPE_OFF) {
				tape_land(e);
			}
			if (e->gr.in) {
				gr_out(e, false);
			} else if (x->tgt >= 0) { /* a granular frozen from outside: live again */
				e->grain.frozen = false;
				e->grain.fill = 0;
			}
		}
		for (int n = 0; n < ENG_SLOTS; n++) {
			slot_play(e, n, a == A_RESET ? false : e->slot[n].rev, a == A_SPEED && arg, a == A_RESET);
		}
		e->flash_fire = e->blk + ENG_MS(40);
		return;
	}
	if (a == A_HCUE) {
		hcue_jump(e, arg, 0);
		return;
	}
	if (a == A_PUNCH) {
		punch(e, arg & 3, !(arg & 4));
		return;
	}
	if (a == A_BACK) {
		sb_restore(e);
		return;
	}
	if (a == A_GDROP) {
		gl_drop(e);
		return;
	}
	if (a == A_GBACK) { /* the granular mode's cue-back, on its bar line */
		gr_out(e, true);
		return;
	}
	if (a == A_LOOP) {
		if (e->pad.key) { /* a roll pad's: slip from here */
			gl_put(e, GL_ROLL, (unsigned)e->pad.key);
			e->pad.fired = true;
			e->pad.m = anchor;
		}
		for (int j = 0; j < ENG_SONGS; j++) {
			struct eng_tl *t = &e->tl[j];

			if (t->used && t->run && m >= t->run_at) {
				t->la = t->S - tl_frames(t, m - anchor);
				t->lz = t->la + loop_len(e, t, e->loop_e);
				t->lp = true;
			}
		}
		e->loop_on = true;
		e->flash_fire = e->blk + ENG_MS(40);
		return;
	}
	if (a == A_LEN || a == A_LENH) {
		int ex = e->loop_e + arg;

		if (ex < -5 || ex > loop_emax(e)) {
			return;
		}
		e->loop_e = (int8_t)ex;
		e->flash_fire = e->blk + ENG_MS(40);
		for (int j = 0; e->loop_on && j < ENG_SONGS; j++) {
			struct eng_tl *t = &e->tl[j];
			int64_t len = loop_len(e, t, ex);

			if (!t->used || !t->lp) {
				continue;
			}
			if (a == A_LENH && t->S >= t->la + len) {
				/* shorter, the song past its new end: the loop is the part the song is
				 * in (it plays on without a jump; a jump back to the start would wait
				 * for blocks that are not read yet)
				 */
				t->la += (t->S - t->la) / len * len;
			}
			t->lz = t->la + len;
			if (t->S >= t->lz) {
				t->S = t->la + (t->S - t->la) % len;
				reprime_aligned(e, j);
			}
		}
		return;
	}
	if (a == A_LROLL && e->loop_on) {
		int tries = (arg < 0 ? -arg : arg) - 1;

		arg = arg < 0 ? -1 : 1;
		for (int j = 0; j < ENG_SONGS; j++) {
			const struct eng_tl *t = &e->tl[j];
			int64_t d = (t->lz - t->la) * arg;

			if (t->used && t->lp && (t->la + d < 0 || t->lz + d > tl_end(t))) {
				nack(e, ENG_NK_RANGE);
				return;
			}
		}
		if (e->playing && !lroll_ready(e, arg) && e->npend < ENG_PEND && tries < 8) {
			/* where it goes is not read yet (it jumped there and underran): later, read ahead meanwhile */
			pend_add(e, A_LROLL, (int8_t)(arg * (tries + 2)), e->M + ((int64_t)(8 * ENG_BLOCK) << tries), anchor);
			return;
		}
		for (int j = 0; j < ENG_SONGS; j++) {
			struct eng_tl *t = &e->tl[j];
			int64_t d = (t->lz - t->la) * arg;

			if (t->used && t->lp) {
				t->la += d;
				t->lz += d;
				t->S += d;
				reprime_aligned(e, j);
			}
		}
		e->flash_fire = e->blk + ENG_MS(40);
	}
}

/* A trigger action pressed at master frame raw: now (late window, snap off) or queued. */
static void trigger(struct eng *e, uint8_t a, int8_t arg, int64_t raw)
{
	int64_t anchor, at;

	if (!e->playing) {
		if (a == A_LEN || a == A_LENH || a == A_CHORD || a == A_STRUM) {
			act(e, a, arg, raw, 0);
		}
		return;
	}
	at = snap(e, raw, &anchor);
	if (at <= e->M || e->npend == ENG_PEND) {
		act(e, a, arg, anchor, 0);
		return;
	}
	pend_add(e, a, arg, at, anchor);
}

/* ---- controls ---- */

/* A cut is a cut: one block's ramp against clicks, never a fade (user decision: no fade-mute
 * option; players fade with the fader, then cut).
 */
static void update_mutes(struct eng *e)
{
	unsigned held = e->keys & TRACKS;
	int solo = popcount4(held) == 3 && e->ctx == C_TRACK ? __builtin_ctz(~held & TRACKS) : -1;

	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		float want = (n == solo || !(s->cut || s->setup)) && !e->gr.hold && !((e->bk.dip | e->spd_dip) >> n & 1u) ? 1.0f : 0.0f;

		if (want > s->mute.tgt) { /* an un-cut takes its voices' cost back: the cap */
			s->mute.tgt = want;
			if (!cpu_ok(e)) {
				s->mute.tgt = 0.0f;
				s->cut |= n != solo;
				nack(e, ENG_NK_CPU);
				continue;
			}
			s->mute.tgt = 0.0f;
		}
		if (s->mute.tgt != want) {
			ramp_to(&s->mute, want, ENG_BLOCK); /* silent by the end of this block */
		}
	}
}

/* Slot n plays in direction rev at speed half from now: the drop's, a whole-mix speed change's
 * and the reset's. Half speed is admitted (the cap, the read rate): refused = a nack. The reset
 * is not asked the wash's busy rule: it is the way out. Reversed, the slot plays a loop of the
 * bars before its place (rev_loop): under a bar into its song that is refused, a nack, and
 * nothing changes. Un-reversed, it is back on its song's timeline, at half speed too.
 */
static void slot_play(struct eng *e, int n, bool rev, bool half, bool reset)
{
	struct eng_slot *s = &e->slot[n];

	if (rev == s->rev && half == s->half) {
		return;
	}
	for (int i = 0; rev && !s->rev && i < 2; i++) { /* reversed: a loop of the bars before its place */
		int m = i ? s->vb : s->va;

		if (m >= 0 && !e->voice[m].hold && !rev_len(e, &e->voice[m], voice_place(&e->voice[m]))) {
			nack(e, ENG_NK_RANGE); /* under a bar into the song: nothing changes */
			return;
		}
	}
	if (half != s->half) {
		bool h0 = s->half, ok;

		if (!half && !reset && bk_busy(e)) { /* back to full speed: twice the reads */
			return;
		}
		s->half = half; /* resampling or not: the cap */
		ok = cpu_ok(e);
		s->half = h0;
		if (!ok || !admit(e, n, half, 0)) {
			nack(e, ok ? ENG_NK_READ : ENG_NK_CPU);
			return;
		}
	}
	bool on = rev && !s->rev, off = !rev && s->rev;

	s->rev = rev;
	s->half = half;
	if (e->brp.slot == n) {
		br_clear(e); /* the drop takes the voice: it rejoins below */
	}
	for (int i = 0; i < 2; i++) {
		int m = i ? s->vb : s->va;
		struct eng_voice *v = m >= 0 ? &e->voice[m] : NULL;

		if (!v || v->hold) {
			if (v) { /* (its loop when it starts, if it has a bar there: voice_start) */
				v->dir = rev && rev_len(e, v, (int64_t)((uint64_t)v->ipos << 32)) ? -1 : 1;
			}
			continue;
		}
		if (on) { /* its loop, from where it is */
			(void)rev_loop(e, v, voice_place(v));
			turn(e, v, -1);
			v->rj = 0;
		} else if (off && v->det && !half) { /* in a brake: it lands on the timeline (tape_land) */
			v->rj = 0;
			v->rl = 0;
			v->dir = 1;
		} else if (off) {
			/* out of its reversed loop: back on the song's timeline always, at half speed too (it
			 * plays on at half from where the song is, never from inside its loop); when the
			 * song's blocks there are read (rev_back), now if they are
			 */
			if (e->playing && !v->det && !(v->bk & BK_FROZEN) && !rej_ready(e, v)) {
				v->rj = REJ_CAP;
			} else {
				rev_out(e, v);
			}
		} else if (!v->det && aligned(e, m)) { /* rejoin the song's timeline */
			v->dir = 1;
			(void)reprime(e, v, e->tl[v->tl].S, tl_frac(&e->tl[v->tl]));
		}
	}
}

/* Track setup drop: toggles chosen while held apply now (reverse, half speed). */
static void drop(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	bool rev = s->rev ^ s->prev, half = s->half ^ s->phalf;

	s->prev = s->phalf = false;
	slot_play(e, n, rev, half, false);
}

static void track_key(struct eng *e, int n, bool dn)
{
	struct eng_slot *s = &e->slot[n];
	bool was = s->cut;

	if (dn) {
		chord_pick(e, n, ENG_SRC_TOUCH);
		e->gcut &= (uint8_t)~(1u << n); /* the hand's from here: the guard's cut does not return */
		if (e->ch.xs == n) {
			e->ch.xs = -1; /* nor the chord's */
		}
		s->pre = s->cut;
		s->cut = !s->cut;
		s->tdown = e->blk;
		s->setup = false;
	} else if (s->setup) {
		s->cut = s->pre; /* a setup key never changes the cut: a cut slot stays cut */
		s->setup = false;
		drop(e, n);
	} else if (e->blk - s->tdown >= TRK_TAP_BLOCKS) {
		s->cut = s->pre; /* hold = momentary */
	}
	if (s->cut != was) {
		gl_put(e, GL_CUT + n, s->cut);
	}
	update_mutes(e);
}

static void master_step(struct eng *e, int d)
{
	int m = e->mvol + d;

	e->mvol = (uint8_t)(m < 0 ? 0 : m > MVOL_STEPS ? MVOL_STEPS : m);
	ramp_to(&e->master, (float)e->mvol / MVOL_STEPS, ENG_BLOCK);
	e->show_vol = e->blk + ENG_MS(1000);
}

/* Function + rwd / fwd tapped: the whole song a step slower / faster (spd_tab; the pitch goes
 * with it, as a tape's). Gridded songs follow the master tempo, so the tempo takes the step on
 * the next beat point and the grid keeps its place; the others turn at once. Admitted like any
 * start: the reads and the resampling voices at the new speed must fit, else a nack and the
 * speed stays. Not under a MIDI clock (it holds the tempo).
 */
static bool speed_go(struct eng *e, int to, bool must)
{
	int was = e->spd_i;
	uint32_t bpm = e->bpm;

	e->spd_i = (int8_t)to;
	uint32_t want = spd_mul(e, e->spd_base);

	e->bpm = bpm ? want : 0; /* as it would be: the admission's numbers */
	retempo_as(e, true);
	/* (the ring down its ladder for it; room a band fade away will do: the step lands on a beat) */
	bool rd = admit(e, -1, false, 0), ok = rd && (lad_fit(e, LAD_LOW) || e->gr.lad_wait);

	e->gr.lad_wait = false;
	e->bpm = bpm;
	if (!ok && !must) {
		e->spd_i = (int8_t)was;
		retempo(e);
		e->refusals++;
		nack(e, rd ? ENG_NK_CPU : ENG_NK_READ);
		return false;
	}
	e->flash_fire = e->blk + ENG_MS(40);
	if (!bpm) {
		return true; /* no master tempo: the songs' own, turned already */
	}
	if (e->playing && e->started) {
		e->spd_i = (int8_t)was; /* the songs keep their speed until the beat point */
		retempo(e);
		e->spd_i = (int8_t)to;
		grid_rebase(e);
		e->bpm_tgt = want;
		e->bpm_steps = 1;
		e->spd_turn = true;
	} else {
		e->bpm = want;
		e->bpm_steps = 0;
		e->spd_turn = true;
		spd_land(e);
		retempo(e);
	}
	return true;
}

static void speed_step(struct eng *e, int dir)
{
	int was = e->spd_i, to = was + dir;

	if (to < -SPD_N || to > SPD_N || e->ck.on) {
		nack(e, e->ck.on ? ENG_NK_STATE : ENG_NK_RANGE);
		return;
	}
	if (dir > 0 && bk_busy(e)) {
		return;
	}
	if (to * dir > 0 && e->spd_hold && (int32_t)(e->blk - e->spd_hold) < 0) {
		e->refusals++;
		nack(e, ENG_NK_CPU); /* the guard took a step back: not away from x 1 again yet */
		return;
	}
	if (!was) {
		e->spd_base = e->bpm_steps ? e->bpm_tgt : e->bpm; /* the tempo the steps scale */
	}
	(void)speed_go(e, to, false);
}

/* The reset (Play tapped three times): on the next beat the loop off, every slot at full speed
 * forward, and the song speed back to x 1 on the same beat: the reset rides the speed's step
 * (eng.rst) and is made where that lands, a beat later if its tracks are not read yet. x 1 is
 * what costs least: never refused.
 */
static void reset_ask(struct eng *e)
{
	if (e->spd_i && !e->ck.on && speed_go(e, 0, true) && e->bpm_steps == 1) {
		e->rst = true;
		return;
	}
	on_beat(e, A_RESET, 0);
}

/* The guard's step: the song a step back toward x 1, at once and with the double flash (the
 * caller's). A gridded song's beat keeps its phase: the grid's last point moves by what the part
 * of the beat played is longer or shorter at the new tempo. Then the hand's steps away from x 1
 * are refused for SPD_HOLD. false: the song is at x 1, a MIDI clock holds the tempo, the wash is
 * moving (a step up) or the reads do not fit.
 */
#define SPD_HOLD ENG_MS(5000)

static bool speed_back(struct eng *e)
{
	int was = e->spd_i, to = was > 0 ? was - 1 : was + 1;
	uint32_t bpm = e->bpm;

	if (!was || e->ck.on || (to > was && bk_busy(e))) {
		return false;
	}
	if (bpm && e->playing && e->started) {
		grid_rebase(e);
	}
	int64_t d = (int64_t)((uint64_t)e->M << 32) - e->g0_q; /* into the beat, at the old tempo */

	e->spd_i = (int8_t)to;
	e->bpm = bpm ? spd_mul(e, e->spd_base) : 0;
	retempo_as(e, true);
	if (!admit(e, -1, false, 0)) {
		e->spd_i = (int8_t)was;
		e->bpm = bpm;
		retempo(e);
		return false;
	}
	e->spd_turn = true; /* (at once: the guard's step does not wait for a beat) */
	spd_land(e);
	retempo(e);
	if (bpm && e->playing && e->started) {
		e->g0_q += d - tempo_scale(e, d, bpm);
		grid_moved(e, (int64_t)((uint64_t)e->M << 32), bpm);
	}
	e->bpm_steps = 0;
	e->spd_hold = e->blk + SPD_HOLD ? e->blk + SPD_HOLD : 1;
	return true;
}

/* A single vol press, after the pair window (raw = its press block). */
static void vol_fire(struct eng *e, int up, uint32_t raw)
{
	if (e->ctx == C_HOME) {
		master_step(e, up ? 1 : -1);
		e->vrep = true;
		e->vrep_at = raw + VREP_FIRST;
	} else if (e->ctx == C_FN && e->draw.on && up) {
		tap_tempo(e, raw);
	} else if (e->ctx == C_FN && e->draw.on) { /* vol-: the shape's morph, step <-> smooth */
		uint8_t *m = &e->lane[e->draw.sel].rec[11];

		*m = *m >= 128 ? 0 : 255;
		draw_edit(e);
	} else if (e->ctx == C_FN) {
		master_step(e, up ? 1 : -1); /* (the cue is the rocker's tap) */
	}
	/* (Play or a Track held: the vol keys do nothing, they are volume only) */
}

static void vol_key(struct eng *e, int up, bool dn)
{
	if (e->vswallow) {
		if (!(e->keys & VOLS)) {
			e->vswallow = false; /* both up: vol keys act again */
		}
		return;
	}
	if (dn) {
		if ((e->keys & VOLS) == VOLS) { /* the pair: no single action, ever */
			e->vpend[0] = e->vpend[1] = 0;
			e->vrep = false;
			e->vswallow = true;
			return;
		}
		e->vpend[up] = e->blk + 1;
		e->vraw[up] = e->blk;
		return;
	}
	if (e->vpend[up]) { /* released inside the window: no pair can form any more */
		e->vpend[up] = 0;
		vol_fire(e, up, e->vraw[up]);
	}
	e->vrep = false;
}

static void play_key(struct eng *e, bool dn)
{
	if (dn) {
		gl_unroll(e); /* the master loop is the hand's: a gesture loop's roll lets go */
		if (!e->playing) {
			transport(e, true); /* start: never snapped */
			e->play_at = 0;
			e->ptap = 0;
			return;
		}
		/* taps 1 and 2 act at once (a loop, its release); a 3rd inside the window resets */
		uint8_t n = e->ptap && e->blk - e->ptap_at <= tap_win(e) ? e->ptap + 1 : 1;

		e->ptap = n;
		e->ptap_at = e->blk;
		if (n == 3 && e->snb.st) {
			e->ptap = 0;
			nack(e, ENG_NK_STATE); /* the reset is not undone: left out of the snap-back hold */
			return;
		}
		if (n == 3) {
			e->ptap = 0;
			e->play_at = 0;
			unqueue(e, A_LOOP, -1);
			reset_ask(e);
			return;
		}
		if (e->loop_on && e->loop_latch) {
			loop_off(e); /* a latched loop: this press releases it */
			e->play_at = 0;
			return;
		}
		e->play_at = e->blk + 1;
		e->loop_latch = false;
		trigger(e, A_LOOP, 0, e->M);
		return;
	}
	if (!e->play_at) {
		return;
	}
	e->play_at = 0;
	if (e->blk - e->kdown[ENG_PLAY] < TAP_BLOCKS) {
		e->loop_latch = true; /* tap latches (a pending start stays queued) */
	} else {
		unqueue(e, A_LOOP, -1); /* hold = momentary: release ends it */
		loop_off(e);
		e->ptap = 0;
	}
}

static void layer_home(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->slot[n].wait = true;
		e->slot[n].glide = false;
		e->slot[n].fref = e->fpos[n];
	}
}

/* The granular mode's layer latched, and no key holds another layer: the faders and the Track
 * keys are the mode's, as under Function.
 */
static bool gr_lay(const struct eng *e)
{
	return e->gr.layer && e->cfg.pads == ENG_PAD_GRAIN && e->ctx == C_HOME;
}

/* Function: the faders become the flavor macros, each held until its fader moves. */
static void fn_enter(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->slot[n].mwait = true;
		e->slot[n].mglide = false;
		e->slot[n].mref = e->fpos[n];
	}
}

/* Function released: every macro keeps its value (it lets go only at the bottom, under
 * Function); a v1 record's "springs back" flag is ignored since 0.17.0.
 */
static void fn_leave(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (gl_drives(e, GL_MAC + n)) {
			continue; /* a gesture loop's ride: not the hand's to stop */
		}
		e->slot[n].mglide = false;
		ramp_hold(&e->slot[n].mac);
		/* up: where it rests is the depth its punch pad plays (a punch in rests there too) */
		if (e->slot[n].mac.v > MAC_BOTTOM) {
			e->pad.dep[n] = (uint8_t)(clampf(e->slot[n].mac.v, 0.0f, 1.0f) * 255.0f + 0.5f);
		}
	}
}

static void mix_enter(struct eng *e, int k)
{
	e->mixdir = k == ENG_FWD ? 1 : -1;
	e->mix_touched = false;
	e->roll_idle = e->blk;
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->slot[n].xwait = true;
		e->slot[n].xdead = false;
		e->slot[n].noroll = false;
		e->slot[n].rtl = e->slot[n].ptl;
		e->slot[n].rstem = e->slot[n].pstem;
	}
}

static void mix_leave(struct eng *e)
{
	int k = e->kdown[ENG_FWD] > e->kdown[ENG_RWD] ? ENG_FWD : ENG_RWD;

	if (!e->mix_touched && e->blk - e->kdown[k] < RK_TAP_BLOCKS) {
		if (e->loop_on || pending_on(e, A_LOOP, -1)) {
			/* a clean rocker tap with the Play loop on: its length, rwd half, fwd double */
			trigger(e, A_LENH, k == ENG_FWD ? 1 : -1, e->M);
		} else if (e->cfg.rk_tap == ENG_RT_CUE) {
			cue_step(e, k == ENG_FWD ? 1 : -1); /* a clean rocker tap: cue next / previous */
		}
	}
	if (e->roll == ROLL_HOLD) {
		roll_pause(e);
	}
}

/* ---- the snap-back hold: Function + Play tapped, Function kept down ----
 * The engine sees Function come up SB_BLOCKS after Play did (the home layer: volumes, cuts,
 * loops, reverse / half speed) and keeps what those controls can change; the real release (or
 * the limit) puts it all back on the snap grid. Left out, never half-undone: the granular
 * freeze, the rocker alone (mix-in, cue) and the triple-tap reset. The master volume,
 * the macros and the punch depths are not part of it.
 */

/* The hold's state back: now. Volumes glide 20 ms and wait for a fader move, like any layer. */
static void sb_restore(struct eng *e)
{
	e->snb.st = 0;
	unqueue(e, A_BACK, -1);
	unqueue(e, A_LOOP, -1);
	unqueue(e, A_LEN, -1);
	unqueue(e, A_LENH, -1);
	unqueue(e, A_LROLL, -1);
	unqueue(e, A_SPEED, -1);
	e->rejoin = 0;
	e->play_at = 0; /* a Play still held: its release does nothing */
	e->ptap = 0;
	if (e->loop_on || e->snb.loop) {
		loop_off(e);
	}
	e->loop_e = e->snb.loop_e;
	for (int j = 0; e->snb.loop && j < ENG_SONGS; j++) { /* the loop that was on: where it was */
		struct eng_tl *t = &e->tl[j];

		if (!t->used || !(e->snb.lp >> j & 1u)) {
			continue;
		}
		int64_t len = loop_len(e, t, e->loop_e);

		t->la = e->snb.la[j];
		t->lz = t->la + len;
		t->lp = true;
		if (len > 0 && (t->S < t->la || t->S >= t->lz)) { /* played on: back in, in phase */
			t->S = t->la + (t->S - t->la) - floordiv(t->S - t->la, len) * len;
			reprime_aligned(e, j);
		}
	}
	e->loop_on = e->loop_latch = e->snb.loop;
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		bool cut = s->cut;
		float vol = s->vol.tgt;

		s->cut = s->pre = e->snb.cut >> n & 1u; /* a Track still held lets go to this */
		s->setup = s->prev = s->phalf = false;
		slot_play(e, n, e->snb.rev >> n & 1u, e->snb.half >> n & 1u, false);
		ramp_to(&s->vol, (float)e->snb.vol[n] * (1.0f / 65535.0f), THAW_GLIDE);
		if (e->gl.st != ENG_GL_PLAY) { /* a gesture loop's take keeps the return too */
			if (s->cut != cut) {
				gl_put(e, GL_CUT + n, s->cut);
			}
			if (s->vol.tgt != vol) {
				gl_put(e, GL_VOL + n, (e->snb.vol[n] * 1023u + 32767u) / 65535u);
			}
		}
	}
	update_mutes(e);
	layer_home(e);
	e->flash_fire = e->blk + ENG_MS(40);
}

/* Function up (or the limit): everything back at the snap point (late window, snap off,
 * stopped: at once). The snap is not a key's: a recording's log keeps its own.
 */
static void sb_release(struct eng *e)
{
	int64_t sn = e->jam.snap;

	e->snb.st = 2;
	if (e->playing) {
		trigger(e, A_BACK, 0, e->M);
	} else {
		sb_restore(e);
	}
	e->jam.snap = sn;
}

/* The hold's end: SB_IDLE after the key press at block `at`, SB_MAX after Function went down. */
static void sb_limit(struct eng *e, uint32_t at)
{
	uint32_t idle = at + SB_IDLE - e->blk, max = e->fn_at + SB_MAX - e->blk;

	e->snb.end = e->blk + (idle < max ? idle : max);
}

static void on_key(struct eng *e, int k, bool dn)
{
	unsigned bit = 1u << k;

	if (k == ENG_FN && e->snb.st == 1) { /* held: the engine's Function is up already */
		if (!dn) {
			sb_release(e);
		}
		return;
	}
	if (dn == !!(e->keys & bit)) {
		return;
	}
	if (e->snb.at && (dn || k == ENG_FN)) { /* Function up before the mark, or a key: the jam tap */
		e->snb.at = 0;
		jam_toggle(e);
	}
	bool frozen = e->keys & FREEZE_KEYS;

	e->keys = dn ? e->keys | bit : e->keys & ~bit;
	memset(e->thaw_left, 0, sizeof(e->thaw_left)); /* a key: freezes again or changes the layer */
	e->touched_at = e->blk;
	if (dn) {
		e->kdown[k] = e->blk;
		if (e->snb.st == 1) {
			sb_limit(e, e->blk); /* a key press: the idle limit counts from here */
		}
		if (k != ENG_FN) {
			e->draw.arm = 0; /* draw enters only from a clean tap and a press, nothing between */
		}
		e->gr.tap2 = false;
		if (e->ctx == C_FN && k != ENG_FN) {
			e->fn_touched = e->fn_keyed = true;
		}
		if (e->ctx == C_MIX) {
			e->mix_touched = true;
		}
	}
	if (dn && (bit & VOLS) && (e->keys & VOLS) == VOLS) {
		e->stop_at = e->blk + STOP_BLOCKS; /* the vol pair held 1 s: stop; stopped: back */
	}
	if (dn && e->ctx == C_HOME && (bit & CTX_KEYS) && !(e->snb.st && (bit & ROCKER)) &&
	    !(k <= ENG_T4 && gr_lay(e))) { /* (the latched layer's Track keys hold no layer) */
		e->ctx = k == ENG_FN     ? C_FN
			 : k == ENG_PLAY ? C_PLAY
			 : k <= ENG_T4   ? C_TRACK
					 : C_MIX;
		if (k == ENG_FN) {
			e->fn_at = e->blk;
			e->fn_touched = e->fn_keyed = false;
			fn_enter(e);
			if (e->draw.arm && e->blk <= e->draw.arm && e->cfg.pads == ENG_PAD_GRAIN) {
				e->gr.tap2 = true; /* let go as a tap: the latch; held past one: draw (control) */
			} else if (e->draw.arm && e->blk <= e->draw.arm) {
				draw_enter(e); /* a clean Function tap, then this press: draw */
			}
			e->draw.arm = 0;
		}
		if (e->ctx == C_MIX) {
			mix_enter(e, k);
		}
	}
	if ((k == ENG_VUP || k == ENG_VDN) && e->ctx == C_FN && e->ch.armed) {
		chord_vol(e, k == ENG_VUP, dn);
	} else if (k == ENG_VUP || k == ENG_VDN) {
		vol_key(e, k == ENG_VUP, dn);
	} else if (k == ENG_FN) {
		if (dn && e->ctx == C_TRACK && popcount4(e->keys & TRACKS) == 1) {
			chord_pick(e, __builtin_ctz(e->keys & TRACKS), ENG_SRC_TRACK); /* source select */
		} else if (dn && e->ctx == C_MIX) {
			gl_key(e, e->mixdir > 0); /* a rocker side held, then Function: the gesture loop */
		} else if (!dn && e->ch.armed) {
			chord_fn_up(e);
		}
		if (!dn) { /* Function up: a roll pad lets go, the punches end (the hand's) */
			if (!(e->gl.held >> GL_ROLL & 1u) || e->gl.st != ENG_GL_PLAY) {
				roll_pad_end(e);
			}
			for (int n = 0; n < ENG_SLOTS; n++) {
				if (!(e->gr.layer && e->cfg.pads == ENG_PAD_GRAIN && e->keys >> n & 1u)) {
					punch_key(e, n, false); /* (the latched layer's held action stays) */
				}
			}
			e->pad.first = 0;
			bk_fn_up(e);
		}
	} else if (k <= ENG_T4) {
		if (e->ctx == C_FN && e->draw.on) {
			if (dn) {
				draw_key(e, k); /* select lane n */
			}
		} else if ((e->ctx == C_FN && e->cfg.pads != ENG_PAD_CHORDS) || gr_lay(e)) {
			pad_key(e, k, dn);
		} else if (e->ctx == C_FN) {
			chord_key(e, k, dn);
		} else if (e->ctx == C_TRACK) {
			track_key(e, k, dn);
		} else if (e->ctx == C_MIX && dn) {
			swap(e, k);
		}
	} else if (k == ENG_PLAY) {
		if (e->ctx == C_PLAY) {
			play_key(e, dn);
		} else if (e->ctx == C_FN) {
			if (!pair_stop(e)) {
				e->stop_at = dn ? e->blk + STOP_BLOCKS : 0;
			}
			if (!dn && e->blk - e->kdown[ENG_PLAY] < JAM_TAP_BLOCKS) {
				if (e->playing && !e->draw.on && !e->snb.st) {
					e->snb.at = e->blk + SB_BLOCKS; /* the tap, or the snap-back hold */
				} else {
					jam_toggle(e); /* Function + Play tap: record arm / stop */
				}
			}
		} else if (e->ctx == C_MIX && dn && e->mixdir > 0 && e->nitems &&
			   e->items[e->cue_idx].kind == ENG_IT_JAM) {
			if (!jam_take(e, false)) { /* a jam: re-performed from its start state, on the bar */
				e->refusals++;
				nack(e, ENG_NK_SONG);
			}
		} else if (e->ctx == C_MIX && dn && e->mixdir > 0 && e->nitems &&
			   e->items[e->cue_idx].kind == ENG_IT_SCENE) {
			int why = scene_take(e); /* a scene: every slot at the next bar, or nothing */

			if (why) {
				e->refusals++;
				nack(e, why);
			}
		} else if (e->ctx == C_MIX && dn) {
			take_all(e);
		}
	} else if (k == ENG_RWD || k == ENG_FWD) {
		if (dn && e->ctx == C_TRACK && popcount4(e->keys & TRACKS) == 1) {
			/* Track held + rwd: that stem at half speed; + fwd: reversed; a second press
			 * takes it back. Applied when the Track is let go
			 */
			struct eng_slot *s = &e->slot[__builtin_ctz(e->keys & TRACKS)];

			if (k == ENG_FWD) {
				s->prev = !s->prev;
			} else {
				s->phalf = !s->phalf;
			}
			s->setup = true;
			update_mutes(e);
		} else if (dn && e->ctx == C_PLAY) {
			trigger(e, A_LROLL, k == ENG_FWD ? 1 : -1, e->M); /* loop roll */
		} else if (e->ctx == C_FN && e->draw.on) {
			if (dn) {
				draw_key(e, k); /* the lane rate */
			} else {
				e->draw.show_rate = e->blk + ENG_MS(1000);
			}
		} else if (e->ctx == C_FN && chord_rocker(e, k, dn)) {
			/* armed: strum / hold. A brake held since before the arm lets go with the
			 * last rocker key, whichever layer took the release
			 */
			if (!dn && !(e->keys & ROCKER)) {
				tape_off(e);
			}
		} else if (e->ctx == C_FN && e->cfg.pads == ENG_PAD_CHORDS) {
			; /* a chord set: the rocker is the chords' */
		} else if (dn && e->ctx == C_FN && !(e->keys & ROCKER & ~bit)) {
			/* rwd held past a tap: the brake, where the set has it, and in a granular set
			 * always (the brake lift: the grains go with it); fwd: nothing
			 */
			e->brk_arm = k == ENG_RWD && (e->cfg.fn_brake || e->cfg.pads == ENG_PAD_GRAIN)
					     ? e->blk + SPD_TAP_BLOCKS - 1 : 0; /* (- 1: no press between the tap and the brake) */
			e->bk.fwd = k == ENG_FWD && bk_n(e) ? 1 : 0; /* fwd held: the wash's entry, its freeze */
		} else if (!dn && e->ctx == C_FN) {
			if (e->blk - e->kdown[k] < SPD_TAP_BLOCKS) {
				speed_step(e, k == ENG_FWD ? 1 : -1); /* a tap: the song speed (in a brake too: it lands after the tape start) */
			}
			e->brk_arm = k == ENG_RWD ? 0 : e->brk_arm; /* (fwd tapped with rwd on its way to the brake: both) */
			if (!(e->keys & ROCKER)) {
				tape_off(e);
			}
		}
	}
	if (!(e->keys & CTX_KEYS) && e->ctx != C_HOME) {
		if (e->ctx == C_MIX) {
			mix_leave(e);
		}
		if (e->ctx == C_FN) {
			fn_leave(e);
			/* a granular set: a fader under a resting hand does not spoil a tap (only a key does) */
			bool clean = e->cfg.pads == ENG_PAD_GRAIN ? !e->fn_keyed : !e->fn_touched;

			if (e->draw.on) {
				draw_leave(e);
			} else if (k == ENG_FN && e->gr.tap2) {
				gr_latch(e, !e->gr.layer); /* the second clean tap (not yet FN_TAP_BLOCKS long) */
			} else if (k == ENG_FN && e->blk - e->fn_at < FN_TAP_BLOCKS && clean) {
				e->draw.arm = e->blk + FN_GAP_BLOCKS; /* a clean tap: a press by then draws */
			}
			e->gr.tap2 = false;
		}
		if (e->ctx == C_FN || e->ctx == C_MIX) {
			layer_home(e); /* faders meant something else there */
		}
		e->ctx = C_HOME;
		if ((e->keys & VOLS) != VOLS) {
			e->stop_at = 0;
		}
		update_mutes(e);
	}
	if (frozen && !(e->keys & FREEZE_KEYS)) {
		e->thaw_at = e->blk + 1; /* faders read again: each one's first read is where it was left */
		e->thawn = 0xF;
	}
}

/* The mark with Function still down, alone, playing: the hold begins. The engine's Function
 * comes up as at any release (macros keep, punches end, the faders wait for a move).
 */
static void sb_begin(struct eng *e)
{
	on_key(e, ENG_FN, false);
	e->snb.st = 1;
	sb_limit(e, e->kdown[ENG_PLAY]);
	e->snb.cut = e->snb.rev = e->snb.half = 0;
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		e->snb.cut |= (uint8_t)(s->cut << n);
		e->snb.rev |= (uint8_t)(s->rev << n);
		e->snb.half |= (uint8_t)(s->half << n);
		e->snb.vol[n] = (uint16_t)(clampf(s->vol.tgt, 0.0f, 1.0f) * 65535.0f + 0.5f);
	}
	e->snb.loop = e->loop_on;
	e->snb.loop_e = e->loop_e;
	e->snb.lp = 0;
	for (int j = 0; j < ENG_SONGS; j++) {
		if (e->tl[j].used && e->tl[j].lp) {
			e->snb.lp |= (uint16_t)(1u << j);
			e->snb.la[j] = (int32_t)e->tl[j].la;
		}
	}
}

/* An absolute fader value: after a layer switch it holds until the fader moves thr or more
 * from ref (the pickup), then glides to it, landing on the grid point; then follows (over len).
 * TH_LEFT: the fader's first read after a rail freeze, where it was left under the keys. A
 * value that waits takes it as its ref (the layer changed: it holds until the fader moves from
 * there). A value that followed the fader before the keys keeps following: true, and the caller
 * hands the read back as TH_TAKE once it has held still (the rail may still be settling), for a
 * 20 ms glide to the hand, no pickup.
 */
static bool follow(struct eng *e, struct eng_ramp *r, bool *wait, bool *glide, uint64_t *end,
		   uint16_t *ref, uint16_t val, uint32_t len, int thr, int thaw)
{
	float x = (float)val / 1023.0f;

	if (thaw != TH_MOVE && *wait) {
		*ref = val;
		*glide = false;
		return false;
	}
	if (thaw == TH_LEFT) {
		return true;
	}
	if (thaw == TH_TAKE) {
		*glide = true;
		*end = e->T + THAW_GLIDE;
	}
	if (*wait) {
		int d = (int)val - (int)*ref;

		if (d < thr && d > -thr) {
			return false;
		}
		*wait = false;
		*glide = true;
		*end = glide_end(e);
	}
	if (*glide && e->T < *end) {
		ramp_to(r, x, (uint32_t)(*end - e->T));
		return false;
	}
	*glide = false;
	ramp_to(r, x, len);
	return false;
}

/* Back from the wash's layer the fader is where the layer left it, far from the volume. The
 * volume holds until the fader is moved, and then every move scales it from where the two are
 * now, by the part of the fader's travel left that way: down from (p, v) it is v x pos / p, up
 * it is v + (1 - v) x (pos - p) / (1023 - p). Never against the hand and never a jump, with
 * travel to scale over wherever the hand turns around; at the end of the travel the hand reaches
 * the two meet, and it is the fader again.
 *
 * The fader's noise is no move: the place scaled from (sp0) follows the readings FAD_NOISE
 * behind them, so readings that go back and forth by less move nothing (scaled read by read they
 * would walk the volume to the fader), and it counts as the travel's end where the fader is at
 * its own.
 */
#define VOL_SLEW 0.03f /* of the volume, a block: a fast hand on the plain fader */

static float vol_place(int p)
{
	return clampf((float)(p - FAD_NOISE) / (float)(1023 - 2 * FAD_NOISE), 0.0f, 1.0f);
}

static void vol_scale(struct eng *e, int n, uint16_t val)
{
	struct eng_slot *s = &e->slot[n];
	int p = val > s->sp0 + FAD_NOISE ? val - FAD_NOISE : val + FAD_NOISE < s->sp0 ? val + FAD_NOISE : s->sp0;
	float a = vol_place(s->sp0), b = vol_place(p), v = s->vol.tgt;

	if (p != s->sp0) {
		v = b < a ? v * b / a : b > a ? v + (1.0f - v) * (b - a) / (1.0f - a) : v;
		s->sp0 = (uint16_t)p;
	}
	if (val == 0 || val == 1023) {
		v = (float)val / 1023.0f; /* (the end of its travel, from inside the noise of it too) */
	}
	if (v != s->vol.tgt) {
		float d = v > s->vol.v ? v - s->vol.v : s->vol.v - v;

		/* (where little travel is left the map is steep: no faster than VOL_SLEW a block) */
		ramp_to(&s->vol, v, ENG_BLOCK * (1u + (uint32_t)(d / VOL_SLEW)));
		gl_put(e, GL_VOL + n, (unsigned)(v * 1023.0f + 0.5f));
	}
	float off = v - (float)val / 1023.0f;

	/* (the fader again once the two have met and the volume is there: a read meanwhile would cut to it) */
	s->scale = s->vol.left || off >= 1.0f / 1023.0f || off <= -1.0f / 1023.0f;
}

/* The fader was moved from pos `from`, where it waited: the volume goes with it from here on. */
static void vol_catch(struct eng *e, int n, uint16_t from)
{
	struct eng_slot *s = &e->slot[n];
	int p = e->fpos[n] < from ? from + FAD_NOISE : from - FAD_NOISE; /* (the hand is on its way: no slack to take up) */

	s->wait = false;
	s->glide = false;
	s->scale = true;
	s->sp0 = (uint16_t)(p < 0 ? 0 : p > 1023 ? 1023 : p);
	vol_scale(e, n, e->fpos[n]);
}

/* Fader n's read to what the fader means on this layer. True: left under the keys, to take. */
static bool fader_route(struct eng *e, int n, uint16_t prev, uint16_t val, int thaw)
{
	struct eng_slot *s = &e->slot[n];
	/* the pickup is well above the scan's noise: a still fader (a touch letting go) wakes
	 * neither a macro nor, back home, a volume */
	int pickup = e->cfg.mac_pickup > DEADBAND ? e->cfg.mac_pickup : DEADBAND;

	if (e->ctx == C_FN && e->draw.on) { /* point n of the selected lane, absolute */
		return follow(e, &e->draw.p[n], &e->draw.pw[n], &e->draw.pg[n], &e->draw.pend[n],
			      &e->draw.pref[n], val, ENG_BLOCK, DEADBAND, thaw);
	}
	if ((e->ctx == C_FN || gr_lay(e)) && e->cfg.pads == ENG_PAD_GRAIN) {
		gr_fader(e, n, val, thaw);
		return false;
	}
	if (e->ctx == C_FN && chord_fader(e, n, val)) {
		return false; /* armed: fader 3 bend, fader 4 color */
	}
	float was = e->ctx == C_FN ? s->mac.tgt : s->vol.tgt;
	bool left;

	if (e->ctx == C_FN) { /* the slot's flavor macro, absolute */
		left = follow(e, &s->mac, &s->mwait, &s->mglide, &s->mglide_end, &s->mref, val, ENG_BLOCK,
			      pickup, thaw);
		if (s->mac.tgt != was) {
			gl_put(e, GL_MAC + n, val);
		}
		return left;
	}
	if (e->ctx == C_MIX) {
		mix_fader(e, n, prev, val);
		return false;
	}
	bool held = s->wait;

	if (held && thaw == TH_MOVE && bk_n(e)) {
		return false; /* a song with a baked wash: taken by a deliberate move (bk_pull) */
	}
	if (s->scale && !held && thaw == TH_MOVE) {
		vol_scale(e, n, val);
		return false;
	}
	uint16_t from = s->fref;

	left = follow(e, &s->vol, &s->wait, &s->glide, &s->glide_end, &s->fref, val, ENG_BLOCK, pickup, thaw);
	if (held && !s->wait && e->cfg.pads == ENG_PAD_GRAIN) {
		vol_catch(e, n, from);
	} else if (s->vol.tgt != was) {
		gl_put(e, GL_VOL + n, val);
	}
	return left;
}

static void on_fader(struct eng *e, int n, uint16_t val)
{
	struct eng_slot *s = &e->slot[n];
	float x = (float)val / 1023.0f;
	uint16_t prev = e->fpos[n];
	bool window = e->blk + 1 - e->thaw_at <= THAW_BLOCKS;
	int thaw = (e->thawn >> n & 1) && window ? TH_LEFT : TH_MOVE;

	if (e->thaw_left[n]) { /* left under the keys, not taken yet: still now, or the window over */
		int d = (int)val - (int)prev;

		thaw = !window || (d <= THAW_TOL && d >= -THAW_TOL) ? TH_TAKE : TH_LEFT;
	}
	e->thawn &= (uint8_t)~(1u << n);
	e->fpos[n] = val;
	if (prev == 0xFFFFu) { /* the first reading sets the volume, no glide */
		s->vol.v = s->vol.tgt = x;
		s->vol.left = 0;
		s->fref = s->ftouch = val;
		return;
	}
	if (thaw != TH_MOVE) {
		s->ftouch = val; /* not a touch */
	} else if (val >= s->ftouch + DEADBAND || val + DEADBAND <= s->ftouch) {
		s->ftouch = val; /* a move, not drift: counts as a touch */
		if (e->ctx == C_HOME && !gr_lay(e)) {
			chord_pick(e, n, ENG_SRC_TOUCH);
		}
		e->touched_at = e->blk;
		e->fn_touched |= e->ctx == C_FN;
		if (e->cfg.pads != ENG_PAD_GRAIN) {
			e->draw.arm = 0; /* a macro move: never draw (a granular set: the latch's taps stand) */
		}
		if (e->ctx == C_MIX) {
			e->mix_touched = true;
			s->noroll = true; /* moved by hand: off the roll queue */
		}
	}
	e->thaw_left[n] = fader_route(e, n, prev, val, thaw) ? THAW_STABLE : 0;
}

/* A fader left under the keys that sent no other read for THAW_SCANS scans is still: taken. */
static void thaw_step(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->thaw_left[n] && !--e->thaw_left[n]) {
			fader_route(e, n, e->fpos[n], e->fpos[n], TH_TAKE);
		}
	}
}

/* ---- USB-MIDI clock and transport (engine.h: struct eng_midi, eng.ck) ---- */

bool eng_midi_put(struct eng *e, uint8_t st, uint16_t pos, uint32_t now)
{
	struct eng_midi *q = &e->mi;
	unsigned h = atomic_load_explicit(&q->head, memory_order_relaxed);
	unsigned t = atomic_load_explicit(&q->tail, memory_order_acquire);

	if (st != 0xF8 && st != 0xFA && st != 0xFB && st != 0xFC && st != 0xF2) {
		return true; /* notes, CCs, the rest: not taken */
	}
	if (h - t >= ENG_MIDI_Q) {
		q->lost++;
		return false;
	}
	q->q[h % ENG_MIDI_Q].t = now;
	q->q[h % ENG_MIDI_Q].pos = pos;
	q->q[h % ENG_MIDI_Q].st = st;
	atomic_store_explicit(&q->head, h + 1, memory_order_release);
	return true;
}

/* A clock outcome (live, or a replay's): the master to bpm (Q16.16) now, the grid continuous
 * through the change (the beat's phase kept); 0 = the clock lets go: the project tempo or the
 * lead's BPM again (over 2 bars while playing).
 */
static void ck_tempo(struct eng *e, uint32_t bpm)
{
	uint8_t b[4];

	wr32(b, bpm);
	jam_out(e, ENG_JE_TEMPO, b, 4);
	e->ck.on = bpm != 0;
	e->tap_bpm = bpm;
	if (!bpm) {
		if (e->lead >= 0) {
			set_lead(e, e->lead, true);
		}
		return;
	}
	e->bpm_steps = 0;
	if (!e->beat_q || !e->started) {
		e->bpm = bpm;
		retempo(e);
		return;
	}
	grid_rebase(e);
	int64_t m = (int64_t)((uint64_t)e->M << 32);
	double f = (double)(m - e->g0_q) / (double)e->beat_q; /* into the beat: kept */

	e->bpm = bpm;
	retempo(e);
	e->g0_q = m - (int64_t)(f * (double)e->beat_q);
}

/* Every running song to master frame m of bar 1 (its cue point), the grid's bar 1 at 0. */
static void ck_locate(struct eng *e, int64_t m)
{
	loop_off(e);
	e->M = m;
	e->started = true;
	e->g0_q = 0;
	e->g0_k = 0;
	for (int j = 0; j < ENG_SONGS; j++) {
		struct eng_tl *t = &e->tl[j];

		if (t->used && t->run) {
			t->S = tl_in(t, cue_start(&t->song)) + tl_frames(t, m);
			t->sfrac = 0;
		}
	}
	for (int n = 0; n < ENG_VOICES; n++) {
		if (e->voice[n].tl >= 0 && !e->voice[n].hold && aligned(e, n)) {
			voice_start(e, n);
		}
	}
}

/* The stop gesture again, stopped: the songs back to the start of the bar they stopped in; from a
 * bar's start (or with no tempo, or where that bar starts before the lead song does) to the lead
 * song's start, Play then as the first time. The songs keep their places to each other, a slot
 * off its timeline (reversed, half speed) stays where it is, a loop is let go.
 */
static void go_back(struct eng *e)
{
	if (!e->started || e->lead < 0 || e->ck.on) {
		return;
	}
	const struct eng_tl *l = &e->tl[e->lead];
	int64_t d = e->M - bar_at(e, e->M);
	bool top = !d || tl_frames(l, d) > l->S;

	if (top) {
		d = l->S * 65536 / (int64_t)(l->inc_q >> 16);
	}
	loop_off(e);
	for (int j = 0; j < ENG_SONGS; j++) {
		struct eng_tl *t = &e->tl[j];
		int64_t f = tl_frames(t, d);

		if (t->used && t->run) {
			t->S = (top && j == e->lead) || f > t->S ? 0 : t->S - f;
			t->sfrac = top ? 0 : t->sfrac;
		}
	}
	e->M -= d;
	e->started = !top;
	for (int n = 0; n < ENG_VOICES; n++) {
		if (e->voice[n].tl >= 0 && !e->voice[n].hold && aligned(e, n)) {
			voice_start(e, n);
		}
	}
}

/* A transport outcome (live, or a replay's): ENG_XP_*, pos in 16ths, fr frames the clock is
 * ahead of this block (the play's clock came that long ago).
 */
static void ck_xport(struct eng *e, uint8_t kind, uint16_t pos, uint16_t fr)
{
	uint8_t b[5] = {kind, (uint8_t)pos, (uint8_t)(pos >> 8), (uint8_t)fr, (uint8_t)(fr >> 8)};
	int64_t m = (int64_t)(((uint64_t)pos * (beat_or_nominal(e) >> 2)) >> 32);

	jam_out(e, ENG_JE_XPORT, b, 5);
	switch (kind) {
	case ENG_XP_STOP:
		transport(e, false);
		break;
	case ENG_XP_LOCATE:
		ck_locate(e, m);
		break;
	case ENG_XP_PLAY:
		ck_locate(e, m + fr);
		transport(e, true);
		break;
	case ENG_XP_CONT: /* the songs and the clock on by fr from where they are */
		e->M += fr;
		for (int j = 0; j < ENG_SONGS; j++) {
			if (e->tl[j].used && e->tl[j].run) {
				e->tl[j].S += tl_frames(&e->tl[j], fr);
			}
		}
		for (int n = 0; n < ENG_VOICES; n++) {
			if (e->voice[n].tl >= 0 && !e->voice[n].hold && aligned(e, n)) {
				voice_start(e, n);
			}
		}
		transport(e, true);
		break;
	default:
		break;
	}
}

/* A clock at Q32.32 output frame z: the fit (least squares over the clocks so far, growing to
 * ENG_CK_MEM, then a fixed alpha-beta tracker of that memory). A clock off by over half a
 * clock (a jump, a restart) starts the fit over.
 */
static void ck_clock(struct eng *e, int64_t z)
{
	int64_t p = e->ck.x + e->ck.v, d = z - p, m = e->ck.n < ENG_CK_MEM ? e->ck.n : ENG_CK_MEM;

	if (e->ck.n >= 2 && (d > e->ck.v / 2 || d < -(e->ck.v / 2))) {
		e->ck.n = 0;
	}
	if (!e->ck.n) {
		e->ck.x = z;
		e->ck.v = 0;
		e->ck.nx = 3;
	} else { /* sample m: alpha = 2 (2m + 1) / ((m + 1)(m + 2)), beta = 6 / ((m + 1)(m + 2)) */
		int64_t q = (m + 1) * (m + 2);

		e->ck.x = p + d * (4 * m + 2) / q;
		e->ck.v += d * 6 / q;
	}
	e->ck.n++;
	e->ck.k += e->ck.k >= 0;
	e->ck.seen = e->blk;
}

/* The fit's BPM into the master: at clocks 3, 6, 12 and 24, then at most every 0.5 s. While
 * playing on an anchored clock, the BPM is trimmed (up to 4 %) by the beat's phase against the
 * clock's (k mod 24 = 0 on the DAW's beat): the error closes over 1 s (0.5 s while over 2 ms).
 */
static void ck_commit(struct eng *e)
{
	double bpm = 120000.0 * 4294967296.0 / (double)e->ck.v; /* 2,880,000 frames a minute / 24 */

	if (e->playing && e->started && e->ck.k >= 0 && e->beat_q) {
		int64_t m = e->ck.x - (int64_t)((uint64_t)(e->T - (uint64_t)e->M) << 32);
		int64_t o = (m - e->g0_q) % (int64_t)e->beat_q;
		double d = (double)(e->ck.k % 24) / 24.0 - (double)(o < 0 ? o + (int64_t)e->beat_q : o) /
								   (double)e->beat_q;

		d = d >= 0.5 ? d - 1.0 : d < -0.5 ? d + 1.0 : d;
		d *= (double)(e->beat_q >> 32); /* frames the clock is ahead of us: over 1 s, 0.5 s if > 2 ms */
		d /= d > 96.0 || d < -96.0 ? 24000.0 : 48000.0;
		bpm *= 1.0 + (d > 0.04 ? 0.04 : d < -0.04 ? -0.04 : d);
	}
	bpm = bpm < 30.0 ? 30.0 : bpm > 300.0 ? 300.0 : bpm;
	e->ck.at = e->blk;
	e->ck.nx = e->ck.n < 24 ? (uint8_t)(e->ck.n * 2 > 24 ? 24 : e->ck.n * 2) : 0;
	ck_tempo(e, (uint32_t)(bpm * 65536.0 + 0.5));
}

/* Each block: the messages that came (a replay takes the log's outcomes instead), the clock's
 * loss, a located position once the transport's fade is out, the commit.
 */
static void midi_step(struct eng *e)
{
	struct eng_midi *q = &e->mi;
	unsigned t = atomic_load_explicit(&q->tail, memory_order_relaxed);
	unsigned h = atomic_load_explicit(&q->head, memory_order_acquire);
	bool replay = e->jam.mode >= ENG_JAM_LOAD, ticked = false;
	uint64_t sc = (uint64_t)(48000.0f / e->cfg.live_hz * 4294967296.0f); /* Q32 frames a count */

	for (; t != h; t++) {
		uint8_t st = q->q[t % ENG_MIDI_Q].st;
		int32_t a = (int32_t)(e->lv.now - q->q[t % ENG_MIDI_Q].t);
		int64_t age = (int64_t)((uint64_t)(a > 0 ? a : 0) * sc);

		if (replay) {
			continue;
		}
		if (st == 0xF8) {
			ck_clock(e, (int64_t)(e->T << 32) - age);
			ticked = true;
			if (e->ck.pend) {
				uint16_t fr = (uint16_t)((age >> 32) > 0xFFFF ? 0xFFFF : age >> 32);
				bool at = e->ck.loc || !e->started;

				if (!at) { /* Continue from here: the clock's place = ours */
					int64_t st24 = (int64_t)(e->beat_q / 24);

					e->ck.k = st24 ? (int32_t)(((int64_t)((uint64_t)e->M << 32) - bar_org(e) +
								    st24 / 2) / st24)
						       : 0;
				}
				e->ck.k = at ? (int32_t)e->ck.spp * 6 : e->ck.k < 0 ? 0 : e->ck.k;
				ck_xport(e, at ? ENG_XP_PLAY : ENG_XP_CONT, at ? e->ck.spp : 0, fr);
				e->ck.pend = 0;
				e->ck.loc = e->ck.due = false;
			} else if (e->ck.k < 0 && e->playing && e->started && e->beat_q) {
				int64_t st24 = (int64_t)(e->beat_q / 24); /* unanchored: our place, then locked */
				int64_t m = (int64_t)((uint64_t)e->M << 32) - age;

				e->ck.k = (int32_t)((m - bar_org(e) + st24 / 2) / st24);
				e->ck.k = e->ck.k < 0 ? 0 : e->ck.k;
			}
		} else if (st == 0xFA || st == 0xFC) { /* Start: bar 1 on the next clock; Stop */
			if (e->playing) {
				ck_xport(e, ENG_XP_STOP, 0, 0);
			}
			e->ck.k = -1;
			e->ck.pend = st == 0xFA ? ENG_XP_PLAY : 0;
			e->ck.spp = 0;
			e->ck.loc = e->ck.due = st == 0xFA;
		} else if (st == 0xFB) {
			e->ck.pend = e->playing ? 0 : ENG_XP_CONT;
		} else if (st == 0xF2 && !e->playing) {
			e->ck.spp = q->q[t % ENG_MIDI_Q].pos & 0x3FFF;
			e->ck.loc = e->ck.due = true;
		}
	}
	atomic_store_explicit(&q->tail, t, memory_order_release);
	if (replay) {
		return;
	}
	if ((e->ck.n || e->ck.on) && e->blk - e->ck.seen > ENG_CK_LOST) {
		e->ck.n = 0;
		e->ck.k = -1;
		e->ck.pend = 0;
		if (e->ck.on) {
			ck_tempo(e, 0);
		}
	}
	if (e->ck.due && !e->playing && !e->tg.left) {
		e->ck.due = false;
		ck_xport(e, ENG_XP_LOCATE, e->ck.spp, 0);
	}
	if (ticked && e->ck.n >= 3 &&
	    ((e->ck.nx && e->ck.n >= e->ck.nx) || (e->ck.n > 24 && e->blk - e->ck.at >= ENG_MS(500)))) {
		ck_commit(e);
	}
}

static void apply(struct eng *e, const struct eng_ev *ev)
{
	if (e->port.trace) {
		e->port.trace(e->port.ctx, e->blk, ev);
	}
	switch (ev->type) {
	case ENG_EV_KEY:
		if (ev->a < ENG_KEYS) {
			on_key(e, ev->a, ev->v != 0);
		}
		break;
	case ENG_EV_FADER:
		if (ev->a < ENG_SLOTS) {
			on_fader(e, ev->a, ev->v > 1023 ? 1023 : ev->v);
		}
		break;
	case ENG_EV_READ:
		read_done(e, ev->v != 0);
		break;
	case ENG_EV_RATE:
		e->capacity = ev->v ? ev->v : e->capacity;
		break;
	case ENG_EV_CPU:
		cpu_guard(e);
		break;
	case ENG_EV_USB:
		e->lv.want = ev->v != 0;
		if (!e->lv.want) {
			e->lv.armed = e->lv.cued = false;
		} else if (!e->lv.armed) {
			live_arm(e, true);
		}
		break;
	default:
		break;
	}
}

/* Per-block timers: pair windows, repeats, Function holds, the roll's idle bar. */
/* Slot n's cut (the guard's, a chord's) ends when the cap has room for its voices: an un-cut's
 * admission, without the flash. false = no room yet.
 */
static bool cut_back(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	float m = s->mute.tgt;

	s->mute.tgt = 1.0f;
	bool ok = room(e);

	s->mute.tgt = m;
	if (ok) {
		s->cut = false;
		update_mutes(e);
	}
	return ok;
}

static void tick(struct eng *e)
{
	for (int up = 0; up < 2; up++) {
		if (e->vpend[up] && e->blk - e->vraw[up] >= e->cfg.pair_blocks) {
			e->vpend[up] = 0;
			vol_fire(e, up, e->vraw[up]);
		}
	}
	if (e->vrep && e->ctx == C_HOME && (int32_t)(e->blk - e->vrep_at) >= 0) {
		master_step(e, down(e, ENG_VUP) ? 1 : -1);
		e->vrep_at += VREP_EVERY;
	}
	if (e->stop_at && (e->keys & VOLS) != VOLS &&
	    (pair_stop(e) || !down(e, ENG_FN) || !down(e, ENG_PLAY))) {
		e->stop_at = 0; /* released before 1 s: nothing */
	}
	if (e->stop_at && e->blk >= e->stop_at) {
		e->stop_at = 0;
		if (e->playing) {
			transport(e, false);
		} else {
			go_back(e);
		}
	}
	if (e->brk_arm && (e->ctx != C_FN || !down(e, ENG_RWD))) {
		e->brk_arm = 0;
	}
	if (e->brk_arm && e->blk >= e->brk_arm) { /* Function + rwd held: the brake */
		e->brk_arm = 0;
		tape_on(e);
		if (e->tape != TAPE_OFF && e->cfg.pads == ENG_PAD_GRAIN) {
			/* the brake lift: the grains and what the layer turned on end with it, a
			 * held loop lets go; the release comes back to the dry mix
			 */
			if (e->gr.lp) {
				loop_off(e);
			}
			gr_out(e, false);
			if (bk_n(e)) {
				bk_lift(e, true);
			}
		}
	}
	bk_tick(e);
	lad_tick(e);
	/* The guard's cuts come back by themselves, a slot each GBACK the guard stayed quiet, when
	 * the cap has room for it (an un-cut's admission, without the flash); a slot the hand cut
	 * or un-cut meanwhile is the hand's.
	 */
	if (e->gcut && e->blk - e->gdry_at >= GBACK) {
		e->gdry_at = e->blk;
		if (cut_back(e, __builtin_ctz(e->gcut))) {
			e->gcut &= (uint8_t)(e->gcut - 1u);
		}
	}
	if (e->snb.at && (int32_t)(e->blk - e->snb.at) >= 0) {
		e->snb.at = 0;
		if (e->keys == (1u << ENG_FN) && e->ctx == C_FN && e->playing && !e->draw.on && !e->snb.st &&
		    e->blk - e->fn_at < SB_MAX) {
			sb_begin(e);
		} else {
			jam_toggle(e); /* not the hold's place: the tap, now */
		}
	}
	if (e->snb.st == 1 && (int32_t)(e->blk - e->snb.end) >= 0) {
		sb_release(e); /* the limit: as Function up */
	}
	if (e->snb.st && !e->playing) {
		sb_restore(e); /* stopped: nothing waits for a grid */
	}
	if (e->ctx == C_MIX && e->roll == ROLL_OFF && !e->mix_touched && e->playing && e->beat_q &&
	    (uint64_t)(e->blk - e->roll_idle) * ENG_BLOCK >= bar_q(e) >> 32) {
		e->mix_touched = true; /* one roll per untouched bar */
		roll_begin(e, ROLL_HOLD);
	}
	if (e->gr.tap2 && e->blk - e->fn_at >= FN_TAP_BLOCKS) {
		e->gr.tap2 = false; /* a granular set's second press, held past a tap with no key: draw */
		draw_enter(e);
	}
	e->off_armed = false;
	/* (a replay's log holds no power-off: the Function must be the hand's) */
	if (e->ctx == C_FN && e->keys == (1u << ENG_FN) && !e->playing && !e->fn_touched &&
	    (e->jam.mode != ENG_JAM_PLAY || (e->jam.taken >> ENG_FN & 1u))) {
		uint32_t held = e->blk - e->fn_at;

		e->off_armed = held >= OFF_ARM_BLOCKS;
		if (held == OFF_BLOCKS && e->port.poweroff) {
			e->port.poweroff(e->port.ctx);
		}
	}
	if (!e->playing && e->blk - e->touched_at == AUTO_OFF && e->port.poweroff) {
		e->port.poweroff(e->port.ctx);
	}
}

/* ---- chords ---- */

#define GATE_MIN   12000 /* frames: a tone sounds at least as long as a tap (250 ms) */
#define PAIR_BLOCKS ENG_MS(30)
#define DIP_FRAMES 240   /* re-voice: a tone dips over 5 ms, then retunes */
#define STEP_DIP   120   /* stem arpeggio: the dip before a step */
#define SRC_LAG    720   /* the shifter's mean delay: the note lookup reads this far back */
#define ROLE_OTHER 2
#define CHF_DAMP   64    /* the chord filter's resonance: 128 / Q, Q = 2.0 (181 = no peak, Q 0.707) */
#define CHF_SLEW   683   /* ... and its cutoff's step a block at most: 1/12 octave (of 65535 / 8 an octave) */

static const struct eng_song *lead_song(const struct eng *e)
{
	return e->lead >= 0 ? &e->tl[e->lead].song : NULL;
}

static bool ch_stem(int type)
{
	return type == CH_HARM || type == CH_ARP;
}

static int chord_cost(const struct eng *e)
{
	static const uint8_t cy[CH_TYPES] = {[CH_PAD] = ENG_CY_PAD, [CH_PLUCK] = ENG_CY_PLUCK,
					     [CH_HARM] = ENG_CY_HARM, [CH_ARP] = ENG_CY_SARP};

	/* the chord filter: the pad's own low-pass, a pass over the other sounds' sum */
	return e->ch.on ? e->cfg.cost[cy[e->ch.type]] +
				  (e->cfg.ch_f3 == ENG_F3_FILTER && e->ch.type != CH_PAD ? ENG_CHF_CY : 0)
			: 0;
}

/* The voice of slot n that sounds (the incoming one past the middle of a crossfade), -1. */
static int src_voice(const struct eng *e, int n)
{
	const struct eng_slot *s = &e->slot[n];

	if (s->vb >= 0 && !e->voice[s->vb].hold && s->x.v >= 0.5f) {
		return s->vb;
	}
	return s->va;
}

/* The chord source slot now (the set's mode), -1 = none (a strike nacks). */
static int chord_source(const struct eng *e)
{
	if (e->cfg.chord_src != ENG_SRC_SONG) {
		return e->ch.src >= 0 && src_voice(e, e->ch.src) >= 0 ? e->ch.src : -1;
	}
	const struct eng_song *g = lead_song(e);
	int role = g && g->chord[12] ? g->chord[12] - 1 : 3; /* vocals */

	for (int n = 0; g && n < ENG_SLOTS; n++) {
		int v = src_voice(e, n);

		if (v >= 0 && e->voice[v].tl == e->lead && g->stem[e->voice[v].stem].role == role) {
			return n;
		}
	}
	return -1;
}

/* The slot a chord of sound type cuts while it sounds (set setting `chord replaces`): the lead
 * song's "other" stem, else the chord source slot, else the last slot. -1 = off, the sound
 * plays that stem itself, or the slot is silent already (a hand's cut stays the hand's).
 */
static int chord_cut_slot(const struct eng *e, int type)
{
	const struct eng_song *g = lead_song(e);
	int n = -1, src = chord_source(e);

	if (!e->cfg.ch_cut) {
		return -1;
	}
	for (int i = 0; g && n < 0 && i < ENG_SLOTS; i++) {
		int v = src_voice(e, i);

		if (v >= 0 && e->voice[v].tl == e->lead && g->stem[e->voice[v].stem].role == ROLE_OTHER) {
			n = i;
		}
	}
	n = n >= 0 ? n : src >= 0 ? src : ENG_SLOTS - 1;
	const struct eng_slot *s = &e->slot[n];

	return (ch_stem(type) && src == n) || s->va < 0 || s->cut || s->setup || s->mute.tgt == 0.0f ? -1 : n;
}

/* The chord sound ends: its cost goes, and the slot it cut comes back (in phase: a cut voice's
 * position runs on) when the cap has room, else by itself like a slot the guard cut.
 */
static void chord_off(struct eng *e)
{
	struct eng_chord *c = &e->ch;
	int n = c->xs;

	c->on = false;
	c->csrc = -1;
	c->xs = -1;
	if (n >= 0 && e->slot[n].cut && !cut_back(e, n)) {
		e->gcut |= (uint8_t)(1u << n);
	}
}

/* A source pick (track select, last touched): Track n flashes twice at a change. */
static void chord_pick(struct eng *e, int n, int mode)
{
	if (e->cfg.chord_src != mode || e->ch.src == n) {
		return;
	}
	e->ch.src = (int8_t)n;
	e->ch.flash_n = (int8_t)n;
	e->ch.flash_src = e->blk + ENG_MS(320);
}

/* The chord from the buttons, voiced (led from the last voicing). */
static void chord_calc(struct eng *e)
{
	struct eng_chord *c = &e->ch;
	struct ch_q q = {.key = c->key, .deg = c->deg, .zone = c->zone,
			 .vdn = c->ql[0] != c->qh[0], .vup = c->ql[1] != c->qh[1],
			 .pdn = c->prm[10], .pup = c->prm[9]};
	uint8_t vo[4];

	ch_tones(&q, c->iv, c->hv, &c->root);
	ch_voice(c->iv, c->key & 15, c->prm[5] ? c->prm[5] : 60, c->voiced ? c->vo : NULL, vo);
	memcpy(c->vo, vo, sizeof(vo));
	c->voiced = true;
	c->dsp.root = c->root;
}

static uint64_t out_at(const struct eng *e, int off)
{
	return e->T + (uint64_t)(off < 0 ? 0 : off);
}

/* Re-voice the sounding chord at output frame at: changed tones dip 5 ms and retune (an
 * arpeggio takes the new chord at its next step).
 */
static void chord_revoice(struct eng *e, uint64_t at)
{
	struct eng_chord *c = &e->ch;
	uint8_t old[4];
	int8_t oh[3];

	memcpy(old, c->vo, sizeof(old));
	memcpy(oh, c->hv, sizeof(oh));
	chord_calc(e);
	chord_retune(e, old, oh, at);
}

/* The sounding chord's tones that changed from old / oh: they dip 5 ms and retune (a pluck's
 * string retunes as it rings; an arpeggio takes them at its next step).
 */
static void chord_retune(struct eng *e, const uint8_t *old, const int8_t *oh, uint64_t at)
{
	struct eng_chord *c = &e->ch;

	if (!c->on || c->arp || c->type == CH_ARP) {
		return;
	}
	for (int k = 0; k < (c->type == CH_HARM ? 3 : 4); k++) {
		float nv = c->type == CH_HARM ? (float)c->hv[k] : (float)c->vo[k];
		bool same = c->type == CH_HARM ? oh[k] == c->hv[k] : old[k] == c->vo[k];

		for (int i = 0; i < c->dsp.nev; i++) { /* a strum's tones still to come */
			if (c->dsp.ev[i].kind == CH_EV_ON && c->dsp.ev[i].tone == k) {
				c->dsp.ev[i].v = nv;
			}
		}
		if (!same && c->dsp.t[k].stage && c->type == CH_PLUCK) {
			ch_post(&c->dsp, at, CH_EV_TUNE, k, nv, 0); /* a string retunes as it rings */
		} else if (!same && c->dsp.t[k].stage) {
			ch_post(&c->dsp, at, CH_EV_DIP, k, DIP_FRAMES, 0);
			ch_post(&c->dsp, at + DIP_FRAMES, CH_EV_TUNE, k, nv, 0);
		}
	}
}

/* The chord sound of the lead song, admitted at a Function hold's first strike (the cap): 0, or
 * which rule refuses it (ENG_NK_*).
 */
static int chord_admit(struct eng *e)
{
	struct eng_chord *c = &e->ch;
	const struct eng_song *g = lead_song(e);
	int type = g ? g->chord[0] : CH_PAD;

	if (c->on && !ch_silent(&c->dsp)) {
		type = c->type; /* still sounding: it keeps its sound */
	}
	if (type >= CH_TYPES || type == CH_SLICE || type == CH_SAMPLE || type == CH_STREAM) {
		return ENG_NK_STATE; /* slice / sample: not on the device yet */
	}
	int src = ch_stem(type) ? chord_source(e) : -1;

	if (ch_stem(type) && src < 0) {
		return ENG_NK_EMPTY;
	}
	if (!c->on || c->type != type) {
		c->on = true;
		c->type = (uint8_t)type;
		memcpy(c->prm, g ? g->chord + 1 : (const uint8_t[15]){0}, sizeof(c->prm));
		ch_load(&c->dsp, &e->chb, type, c->prm);
		c->dsp.fc = (uint16_t)(clampf(c->bend.v, 0.0f, 1.0f) * 65535.0f); /* where fader 3 left it */
		for (int i = 0; i < CH_WINS; i++) {
			e->nw[i] = (struct eng_nwin){.vn = -1};
		}
		c->lok = false;
		c->dsp.par = true;
		c->csrc = (int8_t)src;
		/* the slot the chord replaces: its voices' cycles are the chord's room. Admitted as
		 * if cut; the cut itself is the strike's, on its grid point (refused: nothing is cut)
		 */
		int xs = c->xs < 0 ? chord_cut_slot(e, type) : -1;
		float m = xs >= 0 ? e->slot[xs].mute.tgt : 0.0f;

		if (xs >= 0) {
			e->slot[xs].mute.tgt = 0.0f;
		}
		bool ok = cpu_ok(e);

		if (xs >= 0) {
			e->slot[xs].mute.tgt = m;
		}
		if (!ok) {
			chord_off(e);
			return ENG_NK_CPU;
		}
		c->xs = xs >= 0 ? (int8_t)xs : c->xs;
		c->seq = ++e->fx_seq;
	}
	c->key = g ? g->key : 0;
	c->csrc = (int8_t)src;
	return 0;
}

/* Arp rate (chord params byte 7; a rocker hold: fader 1's, once it moved): the step, Q32.32
 * frames of a beat bq.
 */
static uint64_t arp_step(const struct eng *e, uint64_t bq)
{
	static const uint8_t num[9] = {1, 16, 8, 4, 2, 1, 1, 1, 1};
	static const uint8_t den[9] = {4, 1, 1, 1, 1, 1, 2, 4, 8};
	unsigned p = e->ch.arp == 1 && e->ch.rate ? e->ch.rate : e->ch.prm[7];
	int r = p & 15u;

	r = r > 8 ? 0 : r;
	return p & 0x10u ? bq / (3u * den[r]) * (2u * num[r]) : bq / den[r] * num[r];
}

/* What a rocker hold after a strike does (ENG_HOLD_*): the song's, else the set's. */
static int hold_mode(const struct eng *e)
{
	return e->ch.prm[12] ? e->ch.prm[12] - 1 : e->cfg.rocker_hold;
}

/* A rocker hold that steps (arpeggio / ratchet), past a tap: faders 1 / 2 are its rate / gate. */
static bool chord_stepping(const struct eng *e)
{
	return e->ch.arp == 1 && e->blk - e->ch.rk_at >= TAP_BLOCKS;
}

/* The stepping hold ends: macros 1 / 2 wait for a move from where their faders are (a fader
 * moved under a frozen rail: from its first read, like after any freeze).
 */
static void chord_hand_back(struct eng *e)
{
	if (!chord_stepping(e)) {
		return;
	}
	for (int n = 0; n < 2; n++) {
		e->slot[n].mwait = true;
		e->slot[n].mglide = false;
		e->slot[n].mref = e->fpos[n];
	}
	e->thaw_at = e->blk + 1;
	e->thawn |= 3u;
}

/* The first arp point at or after master frame m (bar grid origin). */
static int64_t arp_point(const struct eng *e, int64_t m)
{
	int64_t org = bar_org(e), st = (int64_t)arp_step(e, e->beat_q);
	int64_t k = floordiv((int64_t)((uint64_t)m << 32) - org - 1, st) + 1;
	int64_t p = (org + k * st) >> 32;

	return p >= m ? p : (org + (k + 1) * st) >> 32;
}

/* Start an arpeggio at the first step point at or after output frame t (from step 1). */
static void arp_start(struct eng *e, int kind, int dir, uint64_t t)
{
	struct eng_chord *c = &e->ch;

	c->arp = (uint8_t)kind;
	c->adir = (int8_t)dir;
	c->astep = 1;
	c->amaster = e->playing && e->beat_q;
	if (c->amaster) {
		c->anext = arp_point(e, e->M + (int64_t)(t - e->T));
	} else {
		c->anext = (int64_t)(t << 32);
	}
}

/* The chord's tones let go at output frame at; a tone still to come (a strum's later tones, a
 * strike on a grid point ahead) sounds a tap's length first: nothing queued is left ringing.
 */
static void chord_release(struct eng *e, uint64_t at)
{
	struct chord *d = &e->ch.dsp;

	for (int k = 0; k < CH_TONES; k++) {
		uint64_t t = at;
		bool on = d->t[k].stage;

		for (int i = 0; i < d->nev; i++) {
			if (d->ev[i].kind == CH_EV_ON && d->ev[i].tone == k && d->ev[i].at + GATE_MIN > t) {
				t = d->ev[i].at + GATE_MIN;
				on = true;
			}
		}
		if (on) {
			ch_post(d, t, CH_EV_OFF, k, 0.0f, 0);
		}
	}
}

/* A degree strike on its grid point (off: frames into this block). */
static void chord_strike(struct eng *e, int deg, int off)
{
	struct eng_chord *c = &e->ch;
	uint64_t at = out_at(e, off);

	if (!c->on) {
		return;
	}
	if (c->xs >= 0 && !e->slot[c->xs].cut) { /* the slot the chord replaces drops as it sounds */
		e->slot[c->xs].cut = true;
		update_mutes(e);
	}
	c->deg = (uint8_t)deg;
	c->ql[0] = c->ql[1] = false; /* a latched quality lasts until the next degree */
	for (int i = 0; i < e->npend; i++) { /* a strum still to come plays this strike's chord */
		if (e->pend[i].act == A_STRUM) {
			e->pend[i].arg = (int8_t)(e->pend[i].arg < 0 ? -deg : deg);
		}
	}
	if (c->rk >= 0 && (c->arp || c->dsp.t[0].stage)) {
		chord_revoice(e, at); /* inside a rocker hold: the held chord / the next step */
		return;
	}
	chord_calc(e);
	ch_cancel(&c->dsp, 0, at);
	if (c->type == CH_ARP) { /* a pass from the next grid point, while the degree is held */
		if (c->dsp.t[0].stage) {
			ch_post(&c->dsp, at, CH_EV_DIP, 0, STEP_DIP, 0);
			ch_post(&c->dsp, at + STEP_DIP, CH_EV_TUNE, 0, c->iv[0], 0);
		} else {
			ch_post(&c->dsp, at, CH_EV_ON, 0, c->iv[0], 0);
		}
		arp_start(e, 2, 1, at + 1);
	} else {
		for (int k = 0; k < (c->type == CH_HARM ? 3 : 4); k++) {
			ch_post(&c->dsp, at, CH_EV_ON, k, c->type == CH_HARM ? c->hv[k] : c->vo[k], 0);
		}
	}
	c->gated = true;
	c->gate_min = at + GATE_MIN;
}

/* A whole-chord strum from its grid point, of the phrase's degree |arg|: up (arg > 0) lowest
 * first, at the song's spacing. Another degree than the sounding one is voiced from it first.
 */
static void chord_strum(struct eng *e, int arg, int off)
{
	struct eng_chord *c = &e->ch;
	uint64_t at = out_at(e, off), sp = (uint64_t)(c->prm[6] ? c->prm[6] : 15) * 48u;
	int n = c->type == CH_HARM ? 3 : 4, dir = arg > 0 ? 1 : -1, deg = arg > 0 ? arg : -arg;

	if (!c->on || !c->voiced) {
		return;
	}
	if (c->xs >= 0 && !e->slot[c->xs].cut) { /* the rocker with no strike before it: as a strike */
		e->slot[c->xs].cut = true;
		update_mutes(e);
	}
	if (deg != c->deg) {
		c->deg = (uint8_t)deg;
		c->ql[0] = c->ql[1] = false; /* as at a strike */
		chord_calc(e);
	}
	ch_cancel(&c->dsp, 0, at);
	for (int i = 0; i < n; i++) {
		int k = dir > 0 ? i : n - 1 - i;
		uint64_t t = at + (uint64_t)i * sp;

		if (c->type == CH_ARP) { /* one pass through the tones, the last one holds */
			if (i == 0 && !c->dsp.t[0].stage) {
				ch_post(&c->dsp, t, CH_EV_ON, 0, c->iv[k], 0);
			} else {
				ch_post(&c->dsp, t, CH_EV_DIP, 0, STEP_DIP, 0);
				ch_post(&c->dsp, t + STEP_DIP, CH_EV_TUNE, 0, c->iv[k], 0);
			}
		} else {
			ch_post(&c->dsp, t, CH_EV_ON, k, c->type == CH_HARM ? c->hv[k] : c->vo[k], 0);
		}
	}
	if (c->arp == 2) {
		c->arp = 0;
	}
	c->gated = true;
}

/* Step i of the phrase: a degree 1-7. */
static void phrase_set(struct eng_chord *c, int i, int deg)
{
	c->ph[i >> 1] = (uint8_t)((c->ph[i >> 1] & (i & 1 ? 0x0Fu : 0xF0u)) | (unsigned)deg << (i & 1 ? 4 : 0));
}

static int phrase_at(const struct eng_chord *c, int i)
{
	return c->ph[i >> 1] >> (i & 1 ? 4 : 0) & 15u;
}

/* The chord layer taken for this Function hold: the sound admitted (the cap), the arm. A strike
 * starts a fresh phrase; the rocker's arm (a chord set, no strike before it) keeps the last one.
 * false = refused (the nack).
 */
static bool chord_arm(struct eng *e, bool strike)
{
	struct eng_chord *c = &e->ch;

	if (!c->armed || !c->on) {
		int why = chord_admit(e);

		if (why) {
			nack(e, why);
			return false;
		}
	} else if (ch_stem(c->type)) {
		int src = chord_source(e); /* a source change applies from this strike */

		if (src < 0) {
			nack(e, ENG_NK_EMPTY);
			return false;
		}
		c->csrc = (int8_t)src;
	}
	if (!c->armed) { /* the arm: color triad, bend 0, faders 3 / 4 leave their macros */
		c->armed = true;
		c->zone = 0;
		c->cwait = c->bwait = true;
		c->bglide = false;
		c->cref = e->fpos[3];
		c->bref = e->fpos[2];
		c->rate = c->gate = 0; /* the song's rate, half a step: until fader 1 / 2 moves */
		c->fref[0] = e->fpos[0];
		c->fref[1] = e->fpos[1];
		c->bend = (struct eng_ramp){.v = 0.5f, .tgt = 0.5f};
		if (e->cfg.ch_f3 == ENG_F3_FILTER) { /* open; a tail still ringing opens at the slew */
			c->bend = (struct eng_ramp){.v = 1.0f, .tgt = 1.0f};
			c->dsp.fc = ch_silent(&c->dsp) ? 65535u : c->dsp.fc;
		}
		c->voiced = c->voiced && !ch_silent(&c->dsp);
		ramp_hold(&e->slot[2].mac);
		ramp_hold(&e->slot[3].mac);
		c->phn = strike ? 0 : c->phn; /* a fresh phrase; the rocker's arm goes on with the last one */
	}
	return true;
}

/* Function + Track n (Function first): a degree, a pair re-voices; Track up. The degrees by
 * the set's layout (byte 169): steps = Track n degree n, pairs 1+2 / 3+4 / 2+3 = 5 / 6 / 7;
 * wide = Tracks 1-4 degrees 1, 4, 5, 6, the pairs 2 / 3 / 7.
 */
static void chord_key(struct eng *e, int k, bool dn)
{
	struct eng_chord *c = &e->ch;
	static const int8_t pairs[2][4][4] = {{{0, 5, 0, 0}, {5, 0, 7, 0}, {0, 7, 0, 6}, {0, 0, 6, 0}},
					      {{0, 2, 0, 0}, {2, 0, 7, 0}, {0, 7, 0, 3}, {0, 0, 3, 0}}};
	static const int8_t one[2][4] = {{1, 2, 3, 4}, {1, 4, 5, 6}};
	const int8_t (*pair)[4] = pairs[e->cfg.ch_wide];

	if (!dn) {
		c->dkeys &= (uint8_t)~(1u << k);
		return;
	}
	if (!down(e, ENG_FN)) {
		return; /* Function went up with a Track key held: nothing until it is back */
	}
	if (c->dfirst >= 0 && pair[c->dfirst][k] && e->blk - c->dat <= PAIR_BLOCKS &&
	    (c->dkeys >> c->dfirst & 1u)) {
		int deg = pair[c->dfirst][k];

		c->dkeys |= (uint8_t)(1u << k);
		c->dfirst = -1;
		if (!(c->phn & 0x80u)) { /* the phrase's last chord is the pair's */
			phrase_set(c, c->phn - 1, deg);
		}
		for (int i = 0; i < e->npend; i++) { /* the first key's strike not fired yet */
			if (e->pend[i].act == A_CHORD) {
				e->pend[i].arg = (int8_t)deg;
				return;
			}
		}
		c->deg = (uint8_t)deg;
		chord_revoice(e, e->T);
		return;
	}
	if (!chord_arm(e, true)) {
		return;
	}
	/* the phrase takes the strike (the first 8), and starts over at the next rocker press */
	c->phn &= 0x7Fu;
	if (c->phn < 8) {
		phrase_set(c, c->phn++, one[e->cfg.ch_wide][k]);
	} else {
		c->phn |= 0x80u;
	}
	c->phi = 0;
	c->dkeys = (uint8_t)(1u << k);
	c->dfirst = (int8_t)k;
	c->dat = e->blk;
	trigger(e, A_CHORD, one[e->cfg.ch_wide][k], e->M);
}

/* Hot cue k (1-7) of a song: its song frame (header 36-47: cue k at bits 13 (k - 1), the beat
 * from the downbeat + 1, 0 = none), -1 = none or no tempo.
 */
static int64_t hcue_frame(const struct eng_song *s, int k)
{
	int bit = 13 * (k - 1);
	uint32_t w = 0;

	for (int i = 0; i < 3 && bit / 8 + i < 12; i++) {
		w |= (uint32_t)s->hcue[bit / 8 + i] << 8 * i;
	}
	uint32_t v = w >> bit % 8 & 0x1FFFu;

	if (!v || !s->bpm || k < 1 || k > 7) {
		return -1;
	}
	int64_t f = (int64_t)s->downbeat + (int64_t)(v - 1) * (int64_t)((uint64_t)2880000u * 65536u / s->bpm);

	return f < (int64_t)s->frames ? f : -1;
}

/* The lead song jumps to hot cue k (a loop moves with it), as if `late` master frames ago (a
 * press in the late window: the song stays on the grid); none = a nack.
 */
static void hcue_jump(struct eng *e, int k, int64_t late)
{
	struct eng_tl *t = e->lead >= 0 ? &e->tl[e->lead] : NULL;
	int64_t f = t && t->used && t->run ? hcue_frame(&t->song, k) : -1;

	f = f < 0 ? f : tl_in(t, f);
	if (f < 0) {
		nack(e, ENG_NK_EMPTY);
		return;
	}
	gl_put(e, GL_HCUE, (unsigned)k);
	f += f + tl_frames(t, late) < tl_end(t) ? tl_frames(t, late) : 0;
	if (t->lp) {
		t->la += f - t->S;
		t->lz += f - t->S;
	}
	t->S = f;
	t->sfrac = 0;
	reprime_aligned(e, e->lead);
	e->flash_fire = e->blk + ENG_MS(40);
}

/* A roll pad lets go: the loop ends and the songs go on where they would have been (slip). */
static void roll_pad_end(struct eng *e)
{
	if (!e->pad.key) {
		return;
	}
	gl_put(e, GL_ROLL, 0);
	unqueue(e, A_LOOP, -1);
	for (int j = 0; e->pad.fired && j < ENG_SONGS; j++) {
		struct eng_tl *t = &e->tl[j];

		if (t->used && t->lp) {
			t->S = t->la + tl_frames(t, e->M - e->pad.m);
			t->sfrac = 0;
			reprime_aligned(e, j);
		}
	}
	loop_off(e);
	e->loop_e = e->pad.e0;
	e->pad.key = 0;
	e->pad.fired = false;
}

/* A punch on slot n: its macro jumps to the stored depth (never set: full), or, when it is up,
 * out to the bottom (its value becomes the depth); off: back to where it was. The fader takes
 * the macro again at its next move (pickup). Its effects are admitted like any macro's.
 */
static void punch(struct eng *e, int n, bool on)
{
	struct eng_slot *s = &e->slot[n];
	uint8_t bit = (uint8_t)(1u << n);
	float dep, x;

	gl_put(e, GL_PUNCH + n, on);
	if (e->cfg.pads == ENG_PAD_GRAIN) { /* the granular mode: the pad is an action */
		gr_act(e, n, on);
		return;
	}
	if (on && s->mac.tgt > MAC_BOTTOM) {
		e->pad.dep[n] = (uint8_t)(clampf(s->mac.tgt, 0.0f, 1.0f) * 255.0f + 0.5f);
	}
	dep = e->pad.dep[n] ? (float)e->pad.dep[n] * (1.0f / 255.0f) : 1.0f;
	if (on) {
		e->pad.out = (uint8_t)(s->mac.tgt > MAC_BOTTOM ? e->pad.out | bit : e->pad.out & ~bit);
		x = e->pad.out & bit ? 0.0f : dep;
	} else {
		x = e->pad.out & bit ? dep : 0.0f;
		e->pad.out &= (uint8_t)~bit;
	}
	s->mac.v = s->mac.tgt = x;
	s->mac.left = 0;
	s->mwait = true;
	s->mglide = false;
	s->mref = e->fpos[n];
	e->flash_fire = e->blk + ENG_MS(40);
}

/* A punch pad: the press and the release each land on the snap grid (late window, snap off,
 * stopped: at once). Let go before the press landed, the punch keeps the length it was held.
 */
static void punch_key(struct eng *e, int k, bool dn)
{
	int64_t raw = e->M, anchor, at;

	if (!dn && !(e->pad.thr >> k & 1u)) {
		return;
	}
	e->pad.thr = (uint8_t)(dn ? e->pad.thr | 1u << k : e->pad.thr & ~(1u << k));
	for (int i = 0; !dn && i < e->npend; i++) {
		if (e->pend[i].act == A_PUNCH && e->pend[i].arg == k) {
			raw = e->pend[i].at + (int64_t)(e->blk - e->kdown[k]) * ENG_BLOCK;
		}
	}
	at = e->playing ? snap(e, raw, &anchor) : raw;
	if (at <= e->M) {
		punch(e, k, dn);
	} else if (e->npend < ENG_PEND) {
		pend_add(e, A_PUNCH, (int8_t)(dn ? k : k | 4), at, at);
	} else if (!dn) { /* no room to queue the release: the punch never lands */
		unqueue(e, A_PUNCH, k);
		punch(e, k, false);
	}
}

/* Function + Track n in a pad mode (cfg.pads): hot cues, loop-roll pads, punch pads. */
static void pad_key(struct eng *e, int k, bool dn)
{
	static const int8_t pair[4][4] = {{0, 5, 0, 0}, {5, 0, 7, 0}, {0, 7, 0, 6}, {0, 0, 6, 0}};

	if (e->cfg.pads == ENG_PAD_GRAIN && bk_n(e)) {
		bk_key(e, k, dn); /* a baked wash: the devices' scenes, Track 2 the loop and the lift */
	} else if (e->cfg.pads == ENG_PAD_GRAIN) { /* Track 4 the freeze, 1-3 the actions (as punch pads) */
		if (k < 3) {
			punch_key(e, k, dn);
		} else if (dn) {
			gr_key(e);
		}
	} else if (e->cfg.pads == ENG_PAD_HCUE && dn) {
		int f = e->pad.first - 1;

		if (f >= 0 && pair[f][k] && e->blk - e->pad.at <= PAIR_BLOCKS && down(e, f)) {
			e->pad.first = 0;
			for (int i = 0; i < e->npend; i++) { /* the first key's jump not fired yet */
				if (e->pend[i].act == A_HCUE) {
					e->pend[i].arg = pair[f][k];
					return;
				}
			}
			/* fired already (stopped, or at its point): the pair's cue, placed from the
			 * first key's grid point, as one jump there would have left it */
			hcue_jump(e, pair[f][k], e->M - e->pad.m);
			return;
		}
		e->pad.first = (int8_t)(k + 1);
		e->pad.at = e->blk;
		int64_t anchor = e->M, at = e->playing ? snap(e, e->M, &anchor) : e->M;

		e->pad.m = at <= e->M ? anchor : at;

		if (at <= e->M || e->npend == ENG_PEND) { /* stopped, snap off, the late window */
			hcue_jump(e, k + 1, e->M - anchor);
		} else { /* on the snap grid, as every trigger */
			pend_add(e, A_HCUE, (int8_t)(k + 1), at, at);
		}
	} else if (e->cfg.pads == ENG_PAD_ROLL && dn) {
		if (e->pad.key) { /* another pad while one is held: its length, now */
			e->pad.key = (int8_t)(k + 1);
			gl_put(e, GL_ROLL, (unsigned)k + 1);
			act(e, A_LEN, (int8_t)(-k - e->loop_e), e->M, 0);
			return;
		}
		if (!e->playing || e->loop_on || pending_on(e, A_LOOP, -1)) {
			nack(e, ENG_NK_STATE); /* a master loop of the player's own: the pads keep off it */
			return;
		}
		e->pad.key = (int8_t)(k + 1);
		e->pad.e0 = e->loop_e;
		e->loop_e = (int8_t)-k; /* 1 beat, 1/8, 1/16, 1/32 */
		trigger(e, A_LOOP, 0, e->M);
	} else if (e->cfg.pads == ENG_PAD_ROLL && e->pad.key) {
		unsigned held = e->keys & TRACKS & ~(1u << k);

		if (held) { /* another pad still held: its length */
			int k2 = __builtin_ctz(held);

			e->pad.key = (int8_t)(k2 + 1);
			gl_put(e, GL_ROLL, (unsigned)k2 + 1);
			act(e, A_LEN, (int8_t)(-k2 - e->loop_e), e->M, 0);
		} else {
			roll_pad_end(e);
		}
	} else if (e->cfg.pads == ENG_PAD_PUNCH) {
		punch_key(e, k, dn);
	}
}

/* ---- gesture loops (engine.h, struct eng_gl) ---- */

#define GL_T(x)  ((x) >> 15)
#define GL_C(x)  ((int)((x) >> 10 & 31u))
#define GL_V(x)  ((x) & 1023u)
#define GL_THIN  (ENG_GL_TPB / 4) /* a ride keeps a point a 1/16 */
#define GL_RESV  9                /* events kept for what is held: 4 cuts, 4 punches, the roll */
#define GL_RIDES (0xFFu << GL_VOL)
#define GL_HOLDS (0xFu << GL_CUT | 0xFu << GL_PUNCH | 1u << GL_ROLL)

/* The bar clock at this block's start: ticks into the bar. */
static uint32_t gl_clock(const struct eng *e)
{
	uint64_t bq = e->beat_q;
	int64_t x = (int64_t)((uint64_t)e->M << 32) - e->g0_q;

	if (x < 0) {
		x += (int64_t)bq * 64;
	}
	return (uint32_t)(((uint64_t)x / bq + e->g0_k) % e->bpb) * ENG_GL_TPB +
	       (uint32_t)((uint64_t)x % bq >> 26) * ENG_GL_TPB / (uint32_t)(bq >> 26);
}

/* The loop's lane for control c sounds: it has events and the hand has not taken it. */
static bool gl_drives(const struct eng *e, int c)
{
	const struct eng_gl *g = &e->gl;

	for (int i = 0; g->st == ENG_GL_PLAY && !(g->taken >> c & 1u) && i < g->n; i++) {
		if (GL_C(g->ev[i]) == c) {
			return true;
		}
	}
	return false;
}

/* What the hand is on at a pass's start stays the hand's: a Track held (its slot's cut and
 * punch, the pads), a fader taken that moved in the last 250 ms.
 */
static uint32_t gl_keep(const struct eng *e)
{
	uint32_t k = e->blk - e->gl.hand < ENG_MS(250) ? e->gl.taken & GL_RIDES : 0;

	for (int n = 0; n < ENG_SLOTS; n++) {
		if (down(e, n)) {
			k |= (1u << GL_CUT | 1u << GL_PUNCH) << n | 1u << GL_HCUE | 1u << GL_ROLL;
		}
	}
	return k;
}

/* The hand (or a take's key routing) did v on control c: a take keeps it, a loop gives way. */
static void gl_put(struct eng *e, int c, unsigned v)
{
	struct eng_gl *g = &e->gl;
	uint32_t bit = 1u << c, t = g->pos;

	if (g->self || !g->st) {
		return;
	}
	if (GL_RIDES & bit) {
		g->hand = e->blk;
	}
	if (g->st == ENG_GL_PLAY) {
		g->taken |= bit;
		if ((g->held & bit) && c != GL_ROLL) { /* the loop's punch lets go first */
			g->held &= ~bit;
			g->self = true;
			punch(e, c & 3, false);
			g->self = false;
		}
		g->held &= ~bit; /* a roll goes on as the hand's */
		return;
	}
	if (g->st == ENG_GL_ARM) {
		if ((uint32_t)g->cur + GL_THIN < (uint32_t)e->bpb * ENG_GL_TPB) {
			return; /* before the last 1/16 of the count-in: not the phrase */
		}
		t = 0;
	}
	if (GL_RIDES & bit) { /* a ride: its newest point moves until it is a 1/16 from the one before */
		int p = -1, q = -1;

		for (int i = g->n - 1; i >= 0 && q < 0; i--) {
			if (GL_C(g->ev[i]) == c) {
				q = p < 0 ? q : i;
				p = p < 0 ? i : p;
			}
		}
		if (q >= 0 && GL_T(g->ev[p]) - GL_T(g->ev[q]) < GL_THIN) {
			memmove(&g->ev[p], &g->ev[p + 1], (size_t)(g->n - p - 1) * sizeof(g->ev[0]));
			g->n--;
		}
	}
	if (g->n >= ENG_GL_EV - ((GL_HOLDS & g->held & bit) && !v ? 0 : GL_RESV)) {
		if (!g->full) {
			g->full = true;
			nack(e, ENG_NK_FULL);
		}
		return;
	}
	g->ev[g->n++] = t << 15 | (uint32_t)c << 10 | (v & 1023u);
	if (GL_HOLDS & bit) {
		g->held = v ? g->held | bit : g->held & ~bit;
	}
}

/* The loop's roll pad: v = the pad + 1 (its loop from grid point anchor, or its length while
 * one runs), 0 = let go (the slip). The hand's master loop or pad keeps it out.
 */
static void gl_roll(struct eng *e, unsigned v, int64_t anchor)
{
	struct eng_gl *g = &e->gl;

	if (g->held >> GL_ROLL & 1u) {
		if (v) {
			e->pad.key = (int8_t)v;
			act(e, A_LEN, (int8_t)(1 - (int)v - e->loop_e), e->M, 0);
		} else {
			g->held &= ~(1u << GL_ROLL);
			roll_pad_end(e);
		}
	} else if (v && !e->loop_on && !e->pad.key && !pending_on(e, A_LOOP, -1)) {
		e->pad.key = (int8_t)v;
		e->pad.e0 = e->loop_e;
		e->loop_e = (int8_t)(1 - (int)v);
		act(e, A_LOOP, 0, anchor, 0);
		g->held |= 1u << GL_ROLL;
	}
}

/* The hand's Play: a roll the loop holds ends first, and stays out for the pass. */
static void gl_unroll(struct eng *e)
{
	struct eng_gl *g = &e->gl;

	if (g->st == ENG_GL_PLAY && (g->held >> GL_ROLL & 1u)) {
		g->taken |= 1u << GL_ROLL;
		g->self = true;
		gl_roll(e, 0, 0);
		g->self = false;
	}
}

/* Event i, a ride's point: the value is there from the point before (else it goes there first:
 * false, the point comes again; a macro over this block, a volume no faster than VOL_SLEW, as
 * where the pass begins far from its end or a lane comes back from the hand); then on to the
 * next one when that is near (a line between them). The fader waits for a move, as after any layer.
 */
static bool gl_ride(struct eng *e, int i)
{
	const struct eng_gl *g = &e->gl;
	uint32_t t = GL_T(g->ev[i]), v = GL_V(g->ev[i]), len = ENG_BLOCK;
	int c = GL_C(g->ev[i]);
	struct eng_slot *s = &e->slot[c & 3];
	bool there = (c < GL_MAC ? s->vol.tgt : s->mac.tgt) == (float)v / 1023.0f;

	there = there && (c >= GL_MAC || s->vol.left <= ENG_BLOCK); /* (a volume far from the point is on its way there) */
	if (c >= GL_MAC && e->cfg.pads == ENG_PAD_GRAIN) { /* the granular mode: the fader's macro, stepped */
		there = e->gr.v[c & 3] == (uint8_t)(v >> 2);
		e->gr.v[c & 3] = (uint8_t)(v >> 2);
		gr_apply(e);
		s->mwait = true;
		s->mref = e->fpos[c & 3];
		return there;
	}

	for (int j = i + 1; there && j < g->n && GL_T(g->ev[j]) <= t + 2 * GL_THIN; j++) {
		if (GL_C(g->ev[j]) == c && GL_T(g->ev[j]) > t) {
			uint32_t from = g->pos > t && g->pos < GL_T(g->ev[j]) ? g->pos : t; /* (late to this point: the line ends on time) */

			v = GL_V(g->ev[j]);
			len = (uint32_t)((uint64_t)(GL_T(g->ev[j]) - from) * (e->beat_q >> 32) / ENG_GL_TPB);
			break;
		}
	}
	if (c < GL_MAC) {
		float x = (float)v / 1023.0f, d = x > s->vol.v ? x - s->vol.v : s->vol.v - x;
		uint32_t slew = ENG_BLOCK * (1u + (uint32_t)(d / VOL_SLEW)); /* (far from it, a lane back from the hand: no step) */

		ramp_to(&s->vol, x, len > slew ? len : slew);
		s->wait = true;
		s->glide = false;
		s->fref = e->fpos[c & 3];
	} else {
		ramp_to(&s->mac, (float)v / 1023.0f, len);
		s->mwait = true;
		s->mglide = false;
		s->mref = e->fpos[c & 3];
	}
	return there;
}

/* The loop's events up to tick pos (rest: all that is left of the pass), but the hand's lanes. */
static void gl_run(struct eng *e, uint32_t pos, bool rest)
{
	struct eng_gl *g = &e->gl;

	g->self = true;
	for (; g->i < g->n && (rest || GL_T(g->ev[g->i]) <= pos); g->i++) {
		int c = GL_C(g->ev[g->i]);
		unsigned v = GL_V(g->ev[g->i]);

		if (g->taken >> c & 1u) {
			continue;
		}
		if (c < GL_VOL) {
			e->slot[c].cut = v;
			update_mutes(e);
		} else if (c < GL_PUNCH) {
			if (!gl_ride(e, g->i) && !rest) {
				break;
			}
		} else if (c < GL_HCUE) {
			if (!v != !(g->held >> c & 1u)) {
				punch(e, c & 3, v);
				g->held ^= 1u << c;
			}
		} else {
			int64_t anchor, at = snap(e, e->M, &anchor);

			if (v && !rest && at > e->M && at - e->M <= 4 * ENG_BLOCK) {
				break; /* a block or two before its grid point: there */
			}
			anchor = at > e->M ? e->M : anchor;
			if (c == GL_HCUE) {
				hcue_jump(e, (int)v, e->M - anchor);
			} else {
				gl_roll(e, v, anchor);
			}
		}
	}
	g->self = false;
}

/* The loop goes: what it holds lets go, the cuts it played are as they were before the take. */
static void gl_drop(struct eng *e)
{
	struct eng_gl *g = &e->gl;

	unqueue(e, A_GDROP, -1);
	if (g->st == ENG_GL_PLAY) {
		g->self = true;
		for (int n = 0; n < ENG_SLOTS; n++) {
			if (g->held >> (GL_PUNCH + n) & 1u) {
				punch(e, n, false);
			}
			if (gl_drives(e, GL_CUT + n)) {
				e->slot[n].cut = g->cut0 >> n & 1u;
			}
		}
		gl_roll(e, 0, 0);
		g->self = false;
		update_mutes(e);
	}
	if (g->st) {
		e->flash_fire = e->blk + ENG_MS(40);
	}
	g->st = ENG_GL_OFF;
	g->held = 0;
}

/* The take closes on this bar line: what is still held ends with the loop, then it plays. */
static void gl_close(struct eng *e)
{
	struct eng_gl *g = &e->gl;
	uint32_t end = ((uint32_t)g->bar * e->bpb * ENG_GL_TPB - 1) << 15;

	for (int c = GL_PUNCH; c <= GL_ROLL; c++) { /* (their events were kept free) */
		if (g->held >> c & 1u) {
			g->ev[g->n++] = end | (uint32_t)c << 10;
		}
	}
	for (int n = 0; n < ENG_SLOTS && g->n < ENG_GL_EV; n++) { /* a momentary cut still down */
		if (down(e, n) && e->ctx == C_TRACK && e->slot[n].cut != e->slot[n].pre) {
			g->ev[g->n++] = end | (uint32_t)(GL_CUT + n) << 10 | e->slot[n].pre;
		}
	}
	g->bars = g->bar;
	g->bar = 0;
	g->i = 0;
	g->held = 0;
	g->hand = e->blk - ENG_MS(250);
	g->taken = gl_keep(e);
	g->st = ENG_GL_PLAY;
	e->flash_fire = e->blk + ENG_MS(40);
}

/* Rocker held + Function. fwd: a take begins, or closes (within the late window after a bar
 * line: on it, else on the next); rwd: the loop goes on the snap grid, a take at once.
 */
static void gl_key(struct eng *e, bool fwd)
{
	struct eng_gl *g = &e->gl;

	if (!fwd) {
		if (g->st == ENG_GL_PLAY) {
			trigger(e, A_GDROP, 0, e->M);
		} else {
			gl_drop(e);
		}
		return;
	}
	if (!e->playing || !e->beat_q) {
		nack(e, ENG_NK_STATE); /* no bar clock */
		return;
	}
	uint32_t cur = gl_clock(e);
	bool late = (uint64_t)cur * (e->beat_q >> 32) <= (uint64_t)e->cfg.late_ms * 48u * ENG_GL_TPB;

	if (g->st == ENG_GL_REC && late && g->bar) {
		gl_close(e);
	} else if (g->st == ENG_GL_REC) {
		g->st = ENG_GL_END;
	} else if (g->st == ENG_GL_ARM) {
		gl_drop(e); /* not begun: nothing */
	} else if (g->st != ENG_GL_END) { /* a new take (over a loop: that one goes now) */
		gl_drop(e);
		g->st = late ? ENG_GL_REC : ENG_GL_ARM;
		g->n = g->bar = g->cut0 = 0;
		g->full = false;
		g->cur = (uint16_t)cur;
		g->pos = cur;
		for (int n = 0; n < ENG_SLOTS; n++) {
			g->cut0 |= (uint8_t)(e->slot[n].cut << n);
		}
	}
}

/* Block start: the bar clock's place in the take or the pass; a bar line begins an armed take,
 * closes one that waits for it (or is ENG_GL_BARS long) and wraps the loop; then the loop's
 * events that are due.
 */
static void gl_step(struct eng *e)
{
	struct eng_gl *g = &e->gl;

	if (!g->st) {
		return;
	}
	if (!e->playing || !e->beat_q) {
		gl_drop(e);
		return;
	}
	uint32_t bt = (uint32_t)e->bpb * ENG_GL_TPB, cur = gl_clock(e);
	bool line = cur + bt / 2 < g->cur; /* (a step back is not a bar line) */

	g->cur = (uint16_t)cur;
	if (line && g->st == ENG_GL_ARM) {
		g->st = ENG_GL_REC;
		e->flash_fire = e->blk + ENG_MS(40);
	} else if (line) {
		g->bar++;
	}
	if (line && (g->st == ENG_GL_END || (g->st == ENG_GL_REC && g->bar == ENG_GL_BARS))) {
		gl_close(e);
	} else if (line && g->st == ENG_GL_PLAY && g->bar >= g->bars) {
		gl_run(e, 0, true);
		g->bar = 0;
		g->i = 0;
		g->taken = gl_keep(e);
	}
	g->pos = g->bar * bt + cur;
	if (g->st == ENG_GL_PLAY) {
		gl_run(e, g->pos, false);
	}
}

/* The armed rocker in a walk mode (cfg.rk_atap): the voicing's inversion up / down (fwd / rwd)
 * or an octave; the sounding chord retunes, the next strikes lead from it. Out of range: a nack.
 */
static void chord_walk(struct eng *e, int dir)
{
	struct eng_chord *c = &e->ch;
	uint8_t old[4], vo[4];
	int8_t oh[3];

	memcpy(old, c->vo, sizeof(old));
	memcpy(oh, c->hv, sizeof(oh));
	memcpy(vo, c->vo, sizeof(vo));
	if (e->cfg.rk_atap == ENG_RA_OCT) {
		for (int i = 0; i < 4; i++) {
			vo[i] = (uint8_t)(vo[i] + 12 * dir);
		}
	} else if (dir > 0) { /* the lowest tone an octave up, on top */
		uint8_t lo = (uint8_t)(vo[0] + 12);

		memmove(vo, vo + 1, 3);
		vo[3] = lo;
	} else { /* the highest an octave down, at the bottom */
		uint8_t hi = (uint8_t)(vo[3] - 12);

		memmove(vo + 1, vo, 3);
		vo[0] = hi;
	}
	if (vo[0] < 24 || vo[3] > 108) {
		nack(e, ENG_NK_RANGE);
		return;
	}
	memcpy(c->vo, vo, sizeof(vo));
	for (int i = 0; e->cfg.rk_atap == ENG_RA_OCT && i < 3; i++) {
		c->hv[i] = (int8_t)(c->hv[i] + 12 * dir);
	}
	chord_retune(e, old, oh, e->T);
}

/* The rocker while Function is held: armed = strum / hold, else the tape (false). A chord set
 * needs no strike first: the press arms, and plays the last phrase on from where it was, or with
 * nothing played yet chord 1.
 */
static bool chord_rocker(struct eng *e, int k, bool dn)
{
	struct eng_chord *c = &e->ch;
	int dir = k == ENG_FWD ? 1 : -1;

	if (!dn) {
		if (c->rkdead) {
			c->rkdead = (e->keys & ROCKER) != 0;
			return true;
		}
		if (c->rk != k) {
			return c->rk >= 0;
		}
		chord_hand_back(e);
		c->rk = -1;
		if (c->arp == 1) {
			if (c->type == CH_ARP) {
				chord_release(e, e->T);
			}
			c->arp = 0; /* a tap: never took over; a hold: the step's gate ends it */
		}
		return true;
	}
	if (c->rkdead) {
		return true;
	}
	bool first = !c->armed || !c->on;

	if (first) {
		if (e->cfg.pads != ENG_PAD_CHORDS) {
			return false;
		}
		if (!chord_arm(e, false)) {
			return true;
		}
		int n = c->phn & 0x7F;

		c->deg = (uint8_t)(n ? phrase_at(c, c->phi % n) : c->deg ? c->deg : 1);
		c->ql[0] = c->ql[1] = false;
		chord_calc(e); /* voiced before the strum's point (a stepping hold reads the tones) */
	}
	if (c->rk >= 0) {
		return true; /* the other rocker key: one strum at a time */
	}
	if (e->cfg.rk_atap != ENG_RA_STRUM && !first) { /* walk: the press moves the voicing, no strum */
		chord_walk(e, dir);
		c->rk = (int8_t)k;
		c->rk_at = e->blk;
		return true;
	}
	int mode = hold_mode(e);

	c->rk = (int8_t)k;
	c->rk_at = e->blk;
	c->gate_min = e->T + GATE_MIN;
	if ((mode == ENG_HOLD_ARP || mode == ENG_HOLD_RATCHET) && e->cfg.rk_atap == ENG_RA_STRUM) {
		arp_start(e, 1, dir, e->T + GATE_MIN);
	}
	/* the phrase's next chord (one strike: that chord every time), around at the end */
	int n = c->phn & 0x7F, deg = n ? phrase_at(c, c->phi % n) : c->deg;

	c->phi = n ? (uint8_t)((c->phi + 1) % n) : 0;
	trigger(e, A_STRUM, (int8_t)(dir * deg), e->M);
	return true;
}

/* Function up: the chord releases (after the keys' gate) and disarms. */
static void chord_fn_up(struct eng *e)
{
	struct eng_chord *c = &e->ch;

	chord_hand_back(e);
	c->armed = false;
	c->dkeys = 0;
	c->dfirst = -1;
	c->rkdead = c->rk >= 0;
	c->rk = -1;
	if (c->arp == 1 || (c->arp == 2 && c->type == CH_ARP)) {
		if (c->type == CH_ARP) {
			chord_release(e, e->T);
		}
		c->arp = 0;
	}
}

/* vol- (0) / vol+ (1) while armed: tap latches until the next degree, hold is momentary. */
static void chord_vol(struct eng *e, int up, bool dn)
{
	struct eng_chord *c = &e->ch;

	c->qh[up] = dn;
	if (!dn && e->blk - e->kdown[up ? ENG_VUP : ENG_VDN] < TAP_BLOCKS) {
		c->ql[up] = !c->ql[up];
	}
	if (c->voiced) {
		chord_revoice(e, e->T);
	}
}

static int zone_of(float x)
{
	return x < 1.0f / 3.0f ? 0 : x < 2.0f / 3.0f ? 1 : 2;
}

static int zone6(float x)
{
	return x < 0.0f ? 0 : x * 6.0f >= 5.0f ? 5 : (int)(x * 6.0f);
}

/* Faders 3 (bend, or the chord filter: chord_tick) and 4 (color) while armed; false = the fader's macro as before. Faders 1 / 2,
 * once moved the macro pickup from where they were at the arm, are a stepping rocker hold's
 * rate (6 zones: 1/4, 1/8, 1/8T, 1/16, 1/16T, 1/32; the next step takes it) and gate (1/8 of
 * the step .. all of it), absolute: under the hold they are only that, else their macros too.
 */
static bool chord_fader(struct eng *e, int n, uint16_t val)
{
	static const uint8_t rates[6] = {5, 6, 0x16, 7, 0x17, 8};
	struct eng_chord *c = &e->ch;
	float x = (float)val / 1023.0f;

	if (!c->armed) {
		return false;
	}
	if (n < 2) {
		int pk = e->cfg.mac_pickup > DEADBAND ? e->cfg.mac_pickup : DEADBAND;
		int d = (int)val - (int)c->fref[n];

		if (n == 1 && (c->gate || d >= pk || d <= -pk)) {
			c->gate = (uint8_t)(32u + val * 223u / 1023u);
		} else if (n == 0 && (c->rate ? zone6(x - 0.02f) == zone6(x + 0.02f) : d >= pk || d <= -pk)) {
			c->rate = rates[zone6(x)];
		}
		return chord_stepping(e);
	}
	if (n == 2) {
		follow(e, &c->bend, &c->bwait, &c->bglide, &c->bend_end, &c->bref, val, ENG_BLOCK, DEADBAND, false);
		return true;
	}
	if (c->cwait) {
		int d = (int)val - (int)c->cref;

		if (d < DEADBAND && d > -DEADBAND) {
			return true;
		}
		c->cwait = false;
	} else if (zone_of(x - 0.03f) != zone_of(x + 0.03f)) {
		return true; /* inside an edge's hysteresis: the zone holds */
	}
	if (zone_of(x) != c->zone) {
		c->zone = (uint8_t)zone_of(x);
		if (c->voiced) {
			chord_revoice(e, e->T);
		}
	}
	return true;
}

/* Fader 3's position as semitones: 0-45 % = -range .. 0, 45-55 % = 0, 55-100 % = 0 .. range. */
static float bend_st(const struct eng_chord *c, float x)
{
	float r = (float)(c->prm[13] ? (c->prm[13] > 24 ? 24 : c->prm[13]) : 2);

	return x < 0.45f ? -r * (0.45f - x) * (1.0f / 0.45f)
	       : x > 0.55f ? r * (x - 0.55f) * (1.0f / 0.45f)
			   : 0.0f;
}

/* ---- note track ---- */

/* The note-track segment of song frame s (-1 = before the first). */
static int64_t note_seg(const struct eng_song *g, int64_t s)
{
	if (!g->bpm || !(g->tflags & T_GRID) || (g->notes_bits & 0x10u)) {
		return s < 0 ? -1 : s / 2400;
	}
	int64_t l16 = (int64_t)(((uint64_t)720000u * 65536u << 16) / g->bpm); /* 1/16, Q16 */
	int64_t db = (int64_t)g->downbeat << 16;

	return floordiv((s * 65536 - db), l16) + (db + l16 - 1) / l16;
}

/* The source voice's track: its timeline, stem and window block of song frame s. */
static bool note_where(const struct eng *e, int vn, int64_t *seg)
{
	const struct eng_voice *v = &e->voice[vn];

	if (v->tl < 0) {
		return false;
	}
	const struct eng_tl *t = &e->tl[v->tl];

	if (!t->song.notes || t->nt.st != 2 || !t->nt.at[v->stem] || v->stem >= 4) {
		return false;
	}
	*seg = note_seg(&t->song, tl_out(t, v->ipos - (int64_t)SRC_LAG * v->dir));
	return *seg >= 0 && *seg < (int64_t)t->nt.len[v->stem] * 512;
}

/* The window pair of voice vn: its own, else the one no source voice holds (a crossfade's
 * two voices keep theirs).
 */
static int nwin(const struct eng *e, int vn)
{
	const struct eng_slot *s = e->ch.csrc >= 0 ? &e->slot[e->ch.csrc] : NULL;

	for (int i = 0; i < CH_WINS; i++) {
		if (e->nw[i].vn == vn) {
			return i;
		}
	}
	for (int i = 0; i < CH_WINS; i++) {
		int o = e->nw[i].vn;

		if (o < 0 || !s || (o != s->va && o != s->vb)) {
			return i;
		}
	}
	return 0;
}

static bool note_sched(struct eng *e)
{
	struct eng_chord *c = &e->ch;
	int64_t seg;

	if (!c->on || !ch_stem(c->type) || c->csrc < 0) {
		return false;
	}
	int vn = src_voice(e, c->csrc);

	if (vn < 0 || e->voice[vn].tl < 0) {
		return false;
	}
	struct eng_voice *v = &e->voice[vn];
	struct eng_tl *t = &e->tl[v->tl];

	if (t->song.notes && !t->nt.st) {
		t->nt.st = 1;
		e->rd.busy = true;
		e->rd.voice = RD_NTH;
		e->rd.n = 1;
		e->rd.item = v->tl;
		e->port.read(e->port.ctx, t->song.lba + t->song.notes, 1, &e->rbuf[0][0]);
		return true;
	}
	if (!note_where(e, vn, &seg)) {
		return false;
	}
	int wi = nwin(e, vn);
	struct eng_nwin *w = &e->nw[wi];

	if (w->vn != vn || w->song != t->song.lba || w->stem != v->stem) {
		*w = (struct eng_nwin){.vn = (int8_t)vn, .song = t->song.lba, .stem = v->stem,
				       .blk = {-1, -1}};
	}
	for (int d = 0; d < 2; d++) { /* this block, then the next one the voice plays */
		int32_t b = (int32_t)(seg / 512) + (d ? v->dir : 0);
		int i;

		if (b < 0 || b >= t->nt.len[v->stem] || (w->blk[0] == b && w->st[0]) ||
		    (w->blk[1] == b && w->st[1])) {
			continue;
		}
		i = w->blk[0] == (int32_t)(seg / 512) && w->st[0] ? 1 : 0;
		if (w->st[i] == 1) {
			return false; /* a read in flight there */
		}
		w->blk[i] = b;
		w->st[i] = 1;
		e->rd.busy = true;
		e->rd.voice = RD_NOTE;
		e->rd.n = 1;
		e->rd.slot[0] = (uint8_t)wi;
		e->rd.slot[1] = (uint8_t)i;
		e->port.read(e->port.ctx, t->song.lba + t->song.notes + t->nt.at[v->stem] + (uint32_t)b, 1,
			     &e->rbuf[0][0]);
		return true;
	}
	return false;
}

static void note_done(struct eng *e, bool ok)
{
	const uint8_t *b = e->rbuf[0];

	if (e->rd.voice == RD_NTH) {
		struct eng_tl *t = &e->tl[e->rd.item];

		t->nt.st = 3;
		if (!ok || memcmp(b, "SP1LNTK1", 8) != 0) {
			return;
		}
		t->nt.tune = (int8_t)b[12];
		for (int s = 0; s < 4; s++) {
			uint16_t at = (uint16_t)(b[16 + 4 * s] | b[17 + 4 * s] << 8);
			uint16_t len = (uint16_t)(b[18 + 4 * s] | b[19 + 4 * s] << 8);

			if (at && (uint32_t)at + len > t->song.notes_len) {
				return;
			}
			t->nt.at[s] = at;
			t->nt.len[s] = at ? len : 0;
		}
		t->nt.st = 2;
		return;
	}
	struct eng_nwin *w = &e->nw[e->rd.slot[0]];
	int i = e->rd.slot[1];

	if (w->st[i] != 1) {
		return; /* the windows were reset meanwhile */
	}
	if (!ok || !e->ch.on || !ch_stem(e->ch.type)) {
		w->st[i] = 0;
		w->blk[i] = -1;
		return;
	}
	memcpy(e->chb.st.win[e->rd.slot[0]][i], b, CH_WIN);
	w->st[i] = 2;
}

/* The source's note now: confident -> the copies follow it; else the last one for a beat,
 * then parallel intervals.
 */
static void note_step(struct eng *e)
{
	struct eng_chord *c = &e->ch;
	int vn = c->csrc >= 0 ? src_voice(e, c->csrc) : -1;
	int thr = c->prm[14] & 7u ? c->prm[14] & 7u : 4;
	int64_t seg;
	bool hit = false;

	if (vn >= 0 && !(c->prm[14] & 8u) && note_where(e, vn, &seg)) {
		int wi = nwin(e, vn);
		const struct eng_nwin *w = &e->nw[wi];

		for (int i = 0; w->vn == vn && i < 2; i++) {
			if (w->st[i] == 2 && w->blk[i] == (int32_t)(seg / 512)) {
				uint8_t x = e->chb.st.win[wi][i][seg % 512];

				if ((x & 15u) < 12 && (x >> 4 & 7u) >= (unsigned)thr) {
					c->lpc = (uint8_t)(((x & 15u) + 12u - (c->key & 15u)) % 12u);
					c->lok = hit = true;
					c->lat = e->T;
				}
			}
		}
	}
	if (!hit && c->lok && e->T - c->lat > beat_or_nominal(e) >> 32) {
		c->lok = false;
	}
	c->dsp.nrel = (float)c->lpc;
	c->dsp.par = !c->lok;
}

/* Per block, before the render: the arpeggio's steps in this block, the gate, bend, pitch,
 * the source tap; the sound ends (its cost with it) once silent.
 */
static void chord_tick(struct eng *e)
{
	struct eng_chord *c = &e->ch;

	e->ctap = -1;
	if (!c->on) {
		return;
	}
	while (c->arp) {
		uint64_t t;

		if (c->amaster && !e->playing) {
			c->amaster = false; /* the clock stopped: on in output frames */
			c->anext = (int64_t)((e->T + (uint64_t)(c->anext > e->M ? c->anext - e->M : 0)) << 32);
		}
		t = c->amaster ? e->T + (uint64_t)(c->anext - e->M) : (uint64_t)c->anext >> 32;
		if (c->amaster && c->anext < e->M) {
			t = e->T;
		}
		if (t >= e->T + ENG_BLOCK) {
			break;
		}
		int oct = (c->prm[8] >> 2 & 3u) + 1, n = 4 * oct, idx;
		uint64_t st = arp_step(e, beat_or_nominal(e));

		if (c->arp == 2 && c->astep >= 4 && !c->dkeys) { /* a tap: one pass, then the release */
			chord_release(e, t);
			c->arp = 0;
			break;
		}
		if (c->arp == 1 && c->astep == 1 && c->type != CH_ARP) {
			chord_release(e, t); /* the strum's tones end where the arpeggio takes over */
			c->gated = false;
		}
		/* a rocker hold's tone length: fader 2's share of the step (half until it moves) */
		uint64_t len = (st >> 32) * (c->arp == 1 && c->gate ? c->gate : 128u) >> 8;

		if (c->arp == 1 && hold_mode(e) == ENG_HOLD_RATCHET) {
			/* ratchet: the whole chord again on its own tones (no tone more than held) */
			for (int k = 0; k < (c->type == CH_ARP ? 1 : c->type == CH_HARM ? 3 : 4); k++) {
				ch_post(&c->dsp, t, CH_EV_ON, k,
					c->type == CH_ARP ? c->iv[0] : c->type == CH_HARM ? c->hv[k] : c->vo[k], 0);
				ch_post(&c->dsp, t + len, CH_EV_OFF, k, 0.0f, 0);
			}
		} else if (c->type == CH_ARP) {
			idx = ch_arp_idx(c->prm[8] & 3u, c->adir, c->astep, c->arp == 2 ? 4 : n, &c->arng);
			ch_post(&c->dsp, t, CH_EV_DIP, 0, STEP_DIP, 0);
			ch_post(&c->dsp, t + STEP_DIP, CH_EV_TUNE, 0, c->iv[idx % 4], idx / 4);
		} else {
			int k = (int)(c->astep % 4u);

			idx = ch_arp_idx(c->prm[8] & 3u, c->adir, c->astep, c->arp == 2 ? 4 : n, &c->arng);
			ch_post(&c->dsp, t, CH_EV_ON, k, c->type == CH_HARM ? c->hv[idx % 3] : c->vo[idx % 4] + 12 * (idx / 4), 0);
			ch_post(&c->dsp, t + len, CH_EV_OFF, k, 0.0f, 0);
		}
		c->astep++;
		if (c->amaster) {
			c->anext = arp_point(e, c->anext + 1);
		} else {
			c->anext += (int64_t)st;
		}
	}
	if (c->gated && !c->dkeys && c->rk < 0 && !c->arp && c->gate_min < e->T + ENG_BLOCK) {
		chord_release(e, c->gate_min > e->T ? c->gate_min : e->T);
		c->gated = false;
	}
	ramp_adv(&c->bend, ENG_BLOCK);
	if (e->cfg.ch_f3 == ENG_F3_FILTER) {
		/* the cutoff follows fader 3 (its pickup glide), CHF_SLEW a block at most; the
		 * resonance eases in over the top eighth, so fully open is the sound unfiltered
		 */
		int d = (int)(clampf(c->bend.v, 0.0f, 1.0f) * 65535.0f + 0.5f) - (int)c->dsp.fc;
		int top = (int)c->dsp.fc + (d > CHF_SLEW ? CHF_SLEW : d < -CHF_SLEW ? -CHF_SLEW : d) - 57344;

		c->dsp.fc = (uint16_t)(top + 57344);
		c->dsp.damp = (uint8_t)(CHF_DAMP + (top > 0 ? (181 - CHF_DAMP) * top / 8191 : 0));
		c->dsp.bend = 0.0f;
	} else {
		c->dsp.damp = 0;
		c->dsp.bend = bend_st(c, c->bend.v);
	}
	if (e->lead >= 0) {
		const struct eng_tl *t = &e->tl[e->lead];

		c->dsp.base = 1200.0f * fx_log2((float)t->inc_q * (1.0f / 4294967296.0f)) +
			      (t->nt.st == 2 ? (float)t->nt.tune : 0.0f);
	}
	if (ch_stem(c->type)) {
		note_step(e);
		e->ctap = c->csrc;
	}
}

/* After the voices: the chord's block into the mix. */
static void chord_mix(struct eng *e, float *L, float *R)
{
	struct eng_chord *c = &e->ch;
	float *y = e->csig; /* the source is in the line first: its buffer takes the chord */

	if (!c->on) {
		return;
	}
	if (e->lch[1] != 0.0f || e->ltone) { /* a tone lane: the filter from the tone param */
		float t = (float)(c->prm[0] ? c->prm[0] : 128) * (1.0f / 255.0f) + e->lch[1];

		c->dsp.cut = 150.0f * fx_exp2(clampf(t, 0.0f, 1.0f) * 7.0f);
		e->ltone = e->lch[1] != 0.0f;
	}
	int nb = ENG_BLOCK >> e->hs;

	if (e->hs) { /* 24 kHz: the stem source held to 48 kHz, the chord decimated back */
		for (int i = ENG_BLOCK - 1; i >= 0; i--) {
			e->csig[i] = e->csig[i >> 1];
		}
	}
	ch_render(&c->dsp, &e->chb, e->csig, y, e->T);
	if (e->hs) {
		float d[ENG_BLOCK / 2];

		decimate(e->cdn, y, d, nb);
		memcpy(y, d, sizeof(d));
	}
	if (e->lch[0] != 0.0f || e->lchg >= 0.0f) { /* a level lane: ramped over the block */
		float g1 = clampf(c->dsp.level + e->lch[0], 0.0f, 1.0f);
		float g0 = e->lchg >= 0.0f ? e->lchg : c->dsp.level;
		float dg = (g1 - g0) * (e->hs ? 1.0f / (ENG_BLOCK / 2) : 1.0f / ENG_BLOCK);

		for (int i = 0; i < nb; i++) {
			float v = y[i] * (g0 + dg * (float)(i + 1));

			L[i] += v;
			R[i] += v;
		}
		e->lchg = e->lch[0] != 0.0f ? g1 : -1.0f;
	} else {
		for (int i = 0; i < nb; i++) {
			float v = y[i] * c->dsp.level;

			L[i] += v;
			R[i] += v;
		}
	}
	if (!c->armed && !c->gated && !c->arp && ch_silent(&c->dsp) && !pending_on(e, A_CHORD, -1) &&
	    !pending_on(e, A_STRUM, -1)) {
		chord_off(e);
	}
}

/* ---- LEDs ---- */

static uint16_t duty(float b)
{
	return (uint16_t)(clampf(b, 0.0f, 1.0f) * clampf(b, 0.0f, 1.0f) * 1023.0f + 0.5f);
}

static bool pending_on(const struct eng *e, uint8_t a, int arg)
{
	for (int i = 0; i < e->npend; i++) {
		if (e->pend[i].act == a && (arg < 0 || e->pend[i].arg == arg)) {
			return true;
		}
	}
	return false;
}

static void leds(struct eng *e)
{
	uint16_t *L = e->led;
	uint32_t t = e->blk;
	float beat_phase = 0.0f;
	int beat = 0;

	const struct fx_grain *gr = &e->grain;
	int gn = e->fx[ENG_FX_GRAIN].tgt; /* the slot granular is on (frozen / filling there) */


	/* Track row: slot levels (default for every context) */
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		float b = clampf(s->vol.v + s->lvol.v, 0.0f, 1.0f) * s->mute.tgt; /* base + lanes */

		if (s->rev || s->half || (s->vb >= 0 && !e->voice[s->vb].hold) || s->mac.v > MAC_BOTTOM ||
		    (gn == n && (gr->frozen || gr->fill))) {
			uint32_t p = t % 500; /* not clean (or a parked mix): breathes at 1 Hz */

			b *= 0.3f + 0.7f * (float)(p < 250 ? p : 500 - p) / 250.0f;
		}
		if (e->cfg.pickup_hint && s->wait && e->fpos[n] != 0xFFFFu) {
			int d = (int)e->fpos[n] - (int)(s->vol.v * 1023.0f);

			if ((d > 31 || d < -31) && t % 250 < 125) {
				b *= 0.7f;
			}
		}
		L[n] = duty(b);
	}
	if (e->playing || e->started) {
		uint64_t bq = beat_or_nominal(e);
		int64_t x = (int64_t)((uint64_t)e->M << 32) - e->g0_q;

		if (x < 0) {
			x += (int64_t)bq * 64;
		}
		beat = (int)(((uint64_t)x / bq + e->g0_k) % e->bpb);
		beat_phase = (float)((uint64_t)x % bq) / (float)bq;
	}
	for (int i = 0; i < 4; i++) {
		L[4 + i] = 0;
	}
	if (e->ctx == C_FN && e->draw.on) { /* Track n = point n, Play k = segment k playing */
		const uint8_t *r = e->lane[e->draw.sel].rec;
		int64_t per = (int64_t)lane_per(e, r[1]);
		int64_t x = (int64_t)((uint64_t)e->M << 32) - (e->beat_q ? bar_org(e) : 0);
		uint32_t up = t - e->draw.at;

		for (int n = 0; n < 4; n++) {
			L[n] = duty((float)r[7 + n] / 255.0f);
		}
		L[4 + (x - floordiv(x, per) * per) * 4 / per] = 1023;
		if ((int32_t)(e->draw.flash - t) > 0) { /* the selected lane blinks twice */
			L[e->draw.sel] = (e->draw.flash - t - 1) / ENG_MS(80) % 2 ? 1023 : 0;
		}
		if ((int32_t)(e->draw.tap_flash - t) > 0) {
			for (int i = 0; i < 4; i++) {
				L[4 + i] = 1023;
			}
		}
		if (e->keys & ROCKER || (int32_t)(e->draw.show_rate - t) > 0) { /* the rate: one of 8 */
			for (int i = 0; i < 8; i++) {
				L[i] = (unsigned)i == (r[1] & 7u) ? 1023 : r[1] & 8u ? duty(0.22f) : 0;
			}
		}
		if (up < ENG_MS(150)) { /* entry: all 8 sweep up once, Play 4 first */
			for (int i = 0; i < 8; i++) {
				L[i] = (uint32_t)(i < 4 ? 4 + i : 7 - i) < (up + 1) * 8 / ENG_MS(150) ? 1023 : 0;
			}
		}
	} else if ((e->ctx == C_FN || gr_lay(e)) && bk_n(e)) {
		/* a baked wash's layer. Track 1, 3, 4: the device on that fader, dim at its bottom, lit in
		 * its first scene, in its second a blink on the beat. Track 2 the wash: lit while a bake
		 * sounds or comes in; the lift armed: a flicker; the freeze: lit with a dark blip twice a
		 * second; the held loop letting go: a blink
		 */
		for (int i = 0; i < 4; i++) {
			L[4 + i] = e->ctx != C_FN ? (e->playing && beat % 4 == i ? 0 : duty(0.5f))
						  : e->playing && beat % 4 == i ? 1023 : duty(0.15f);
			L[i] = !e->bk.v[i] ? duty(0.15f) : e->bk.sc >> i & 1u && beat_phase >= 0.5f ? 0 : 1023;
		}
		L[1] = e->bk.lift ? (t % ENG_MS(60) < ENG_MS(30) ? 1023 : 0)
		       : e->bk.frz ? (t % ENG_MS(500) < ENG_MS(80) ? 0 : 1023)
		       : e->gr.rel ? (t % ENG_MS(250) < ENG_MS(125) ? 1023 : 0)
		       : e->bk.cur > 0 || e->bk.to > 0 ? 1023 : duty(0.15f);
	} else if ((e->ctx == C_FN || gr_lay(e)) && e->cfg.pads == ENG_PAD_GRAIN) {
		for (int i = 0; i < 4; i++) { /* Track 1-3 the actions held, 4 the freeze */
			/* the layer latched: the Play row lit, the beat a dark step across it */
			L[4 + i] = e->ctx != C_FN ? (e->playing && beat % 4 == i ? 0 : duty(0.5f))
						  : e->playing && beat % 4 == i ? 1023 : duty(0.15f);
			L[i] = e->gr.act >> i & 1u ? 1023 : e->gr.in ? duty(0.15f) : 0;
		}
		/* the freeze lit; the interlude without it dim; the cue-back waiting for its bar: a blink */
		L[3] = pending_on(e, A_GBACK, -1) || e->gr.rel ? (t % ENG_MS(250) < ENG_MS(125) ? 1023 : 0)
						  : e->gr.frz || e->gr.lp ? 1023 : e->gr.in ? duty(0.15f) : 0;
	} else if (e->ctx == C_FN) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = e->playing && beat % 4 == i ? 1023 : duty(0.15f);
		}
		for (int n = 0; n < ENG_SLOTS; n++) { /* macro amount; pickup hint until a move */
			const struct eng_slot *s = &e->slot[n];
			float b = s->mac.v;
			int d = (int)e->fpos[n] - (int)(b * 1023.0f);

			if (e->cfg.pickup_hint && s->mwait && e->fpos[n] != 0xFFFFu && (d > 31 || d < -31)) {
				b = b < 0.3f ? (t % 250 < 125 ? 0.3f : 0.0f) : b * (t % 250 < 125 ? 1.0f : 0.7f);
			}
			L[n] = duty(b);
		}
	} else if (e->ctx == C_PLAY) {
		int len = e->loop_e <= -2 ? 1 : e->loop_e <= 0 ? 2 : (1 << e->loop_e) <= e->bpb ? 3 : 4;

		for (int i = 0; i < len; i++) {
			L[4 + i] = 1023;
		}
	} else if (e->ctx == C_TRACK && popcount4(e->keys & TRACKS) == 1) {
		int n = __builtin_ctz(e->keys & TRACKS);
		const struct eng_slot *s = &e->slot[n];

		L[n] = 0;
		L[4] = (s->rev ^ s->prev) ? 1023 : 0;
		L[5] = (s->half ^ s->phalf) ? 1023 : 0;
		L[6] = gn == n && gr->frozen ? 1023 : 0;
		L[7] = gn == n && gr->fill && t % 32 < 16 ? 1023 : 0; /* filling: fast blink */
	} else if (e->ctx == C_MIX) {
		int done = 0, j, k;

		for (int n = 0; n < ENG_SLOTS; n++) {
			const struct eng_slot *s = &e->slot[n];
			bool in = s->vb >= 0 && !e->voice[s->vb].hold;
			float b = 0.15f + 0.85f * (in ? s->x.v : 0.0f); /* dim = old, bright = new */

			if (s->vb >= 0 && e->voice[s->vb].fill && t % 32 < 16) {
				b *= 0.2f; /* filling: fast blink */
			}
			if (e->cfg.pickup_hint && s->xwait && e->fpos[n] != 0xFFFFu) {
				int d = (int)e->fpos[n] - (int)(s->x.v * 1023.0f);

				if ((d > 31 || d < -31) && t % 250 < 125) {
					b *= 0.7f;
				}
			}
			L[n] = duty(b);
			done += !target(e, n, e->mixdir, &j, &k);
		}
		for (int i = 0; i < done; i++) { /* roll progress */
			L[4 + i] = 1023;
		}
	} else if (e->snb.st == 1 && !e->loop_on) { /* the snap-back hold: Function's Play row */
		for (int i = 0; i < 4; i++) {
			L[4 + i] = beat % 4 == i ? 1023 : duty(0.15f);
		}
	} else if (e->playing) {
		if (e->loop_on) {
			for (int i = 0; i < 4; i++) {
				L[4 + i] = beat % 4 == i ? 0 : 1023;
			}
		} else if (beat == 0 && beat_phase < 0.125f) {
			for (int i = 0; i < 4; i++) {
				L[4 + i] = 1023;
			}
		} else {
			L[4 + beat % 4] = 1023;
		}
	}
	/* The song speed, on the Play row's floor (the beat's dot stays on top): while Function is
	 * held and for SPD_SHOW from a step's landing; x 1 the row as it is, a step down a LED dark
	 * from Play 1, a step up a LED at half from Play 4. The brake and its tape start: the four
	 * at the tape's rate, no dot.
	 */
	bool fn = e->ctx == C_FN && !e->draw.on, lay = e->ctx == C_HOME || gr_lay(e);

	if (e->tape != TAPE_OFF && (fn || lay)) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = duty(clampf(e->tape_v, 0.0f, 1.0f));
		}
	} else if (fn || (e->spd_show && lay)) {
		for (int i = 0; i < 4; i++) {
			bool dot = e->playing && beat % 4 == i;

			L[4 + i] = dot ? 1023 : i < -e->spd_i ? 0 : i >= 4 - e->spd_i ? duty(0.5f) : duty(0.15f);
		}
	}
	e->spd_show -= e->spd_show > 0;
	if (e->gl.st && (e->ctx == C_HOME || (e->ctx == C_FN && !e->draw.on))) {
		const struct eng_gl *g = &e->gl;
		bool last = g->st == ENG_GL_PLAY && g->bar + 1 == g->bars && beat == e->bpb - 1;

		for (int i = 0; i < 4; i++) {
			if (g->st == ENG_GL_ARM || g->st == ENG_GL_END || last) {
				/* a take waits for its bar line, the loop is in its last beat: the row blinks */
				L[4 + i] = t % ENG_MS(250) < ENG_MS(125) ? 1023 : 0;
			} else if (g->st == ENG_GL_REC) { /* taking: the beat alone, flickering */
				L[4 + i] = beat % 4 == i && t % 32 < 16 ? 1023 : 0;
			} else if (!L[4 + i]) { /* looping: the row's dark ones glow */
				L[4 + i] = duty(0.15f);
			}
		}
	}
	/* global states, lowest first */
	if (e->npend) { /* snap pending: the action's LED inverts until the fire flash */
		bool row = pending_on(e, A_LOOP, -1) || pending_on(e, A_LEN, -1) || pending_on(e, A_LENH, -1) ||
			   pending_on(e, A_LROLL, -1);

		for (int i = 0; row && i < 4; i++) {
			L[4 + i] = L[4 + i] ? 0 : duty(0.6f);
		}
		for (int n = 0; n < ENG_SLOTS; n++) {
			if (pending_on(e, A_SWITCH, n)) {
				L[n] = L[n] ? 0 : duty(0.6f);
			}
		}
	}
	if ((int32_t)(e->flash_fire - t) > 0) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = 1023;
		}
	}
	if ((int32_t)(e->flash_under - t) > 0) {
		for (int i = 0; i < 4; i++) {
			L[4 + i] = 1023;
		}
	}
	if ((int32_t)(e->show_vol - t) > 0 && e->ctx == C_HOME) {
		float lv = (float)e->mvol / MVOL_STEPS * 4.0f;

		for (int i = 0; i < 4; i++) { /* bottom up: Play 4 = first quarter */
			L[7 - i] = duty(clampf(lv - (float)i, 0.0f, 1.0f));
		}
	}
	if ((int32_t)(e->show_cue - t) > 0) { /* Track row = group (binary), Play row = position */
		unsigned g = e->cue_idx / 4u + 1u;

		for (int i = 0; i < 4; i++) {
			L[i] = g >> i & 1u ? 1023 : 0;
			L[4 + i] = (unsigned)i == e->cue_idx % 4u ? 1023 : 0;
		}
	}
	if (e->snb.st == 1 && e->snb.end - t <= SB_WARN) {
		for (int i = 0; i < 4; i++) { /* its last 2 s: the Play row blinks (as an armed jam's) */
			L[4 + i] = t % ENG_MS(250) < ENG_MS(125) ? 1023 : 0;
		}
	}
	if (e->stop_at) { /* Play row fills over 1 s */
		uint32_t done = STOP_BLOCKS - (e->stop_at - t);

		for (int i = 0; i < 4; i++) {
			L[4 + i] = done * 4 >= (uint32_t)i * STOP_BLOCKS ? 1023 : 0;
		}
	}
	if ((int32_t)(e->ch.flash_src - t) > 0) { /* a new chord source: its Track flashes twice */
		L[e->ch.flash_n] = (e->ch.flash_src - t - 1) / ENG_MS(80) % 2 ? 1023 : 0;
	}
	jam_leds(e, L, beat, beat_phase);
	if ((int32_t)(e->flash_nack - t) > 0) { /* all 8 double flash */
		uint32_t p = (e->flash_nack - t) / ENG_MS(80);

		for (int i = 0; i < 8; i++) {
			L[i] = p % 2 ? 1023 : 0;
		}
	}
	if (e->off_armed) { /* sweep down over 1 s, release cancels */
		uint32_t lit = 8 - (e->blk - e->fn_at - OFF_ARM_BLOCKS) * 8 / (OFF_BLOCKS - OFF_ARM_BLOCKS);

		for (int i = 0; i < 8; i++) {
			int order = i < 4 ? 4 + i : i - 4; /* Play 1..4 first, then Track 1..4 */

			L[i] = (uint32_t)order < lit ? 1023 : 0;
		}
	}
}

/* ---- effects: instances, admission, flavor macros ---- */

enum { NT_EMPTY, NT_FILTER, NT_COLOR, NT_GRAIN, NT_SPACE, NT_WAH, NT_WHAMMY };
enum { MT_NODE, MT_SLOT, MT_BREP };      /* macro target kinds */
enum { SP_BLEND, SP_SEND, SP_DJ, SP_PAN }; /* slot params */
#define FADE     10                      /* dirty-path fade: blocks each way (20 ms) */

#define FILT_DEF  {128, 0, 0, 128, 0, 133, 0, 0, 255} /* lp / hp, off, Q 0.707, LFO 1 bar */
#define COLOR_DEF {0, 0, 0, 255, 0, 0, 0, 0, 255}     /* drive 1, no wow, no crush, tone open */

/* U1, 0.16.0 / 0.16.1, a lo-fi (24 kHz) song, host attached, no audio stream: the render a
 * frame stopped 446-458, 4 stems playing 757-779 while the model said 699: a stopped voice still
 * renders (~30), so VOICE = (765 - OVERHEAD - reads 48) / 4 = 95 (RESAMPLE, XFADE keep their
 * offsets: + 130, + 57); chord harm +276 / +315; f1+color 220
 * and f2+color2 219 (COLOR 135 -> 165); spring with color +383 on the mean (cost line 455):
 * SPRING 195 -> 260. OVERHEAD stays: the stopped render's rise from 407 (0.14.0) may be the USB
 * stack's time inside the window (the report's sw= splits it).
 * 0.16.2 estimates, to re-measure on U1 (cost lines `brake`, `live`): the brake on the master
 * bus, by style (on top of the mix: tape renders it at most once an output block, and less
 * as it slows): BTAPE the bus resampler, BCRUSH, BWASH (host model and the M4 listing, with
 * margin); LIVE a live voice playing the jitter buffer's PCM (linear, no codec): <= a VOICE.
 * U1, 0.23.0, a 48 kHz song, 4 stems playing (the model 820, the mean 838): the chord pad's
 * cost lines 284 and 319 while the table said 216, so a strike was admitted at 1,036 of 1,133,
 * ran at 1,122-1,157 with single blocks past 1,333, and the guard took the chord and then the
 * stems: PAD 216 -> 320 (the larger line: what does not fit is refused).
 * 0.24.0 estimate, to re-measure on U1: VERB, the echo-verb that replaces the spring (284 on
 * that run). Its line is 12 kHz at either engine rate, so its work a second is the same at both;
 * the host's 18-20 cycles an output frame against color's and granular's host / U1 ratios
 * (4.75, 6.5) give 90-130. The model halves every effect at 24 kHz, so the table holds twice
 * the 24 kHz cost (110): right for a lo-fi song, ~100 over at 48 kHz.
 */
const uint16_t eng_cycles[ENG_CY_N] = {
	[ENG_CY_FILTER] = 55, [ENG_CY_SCOOP] = 55, [ENG_CY_MIDS] = 60, [ENG_CY_COLOR] = 165,
	[ENG_CY_VERB] = 220, [ENG_CY_WAH] = 90, [ENG_CY_DUCK] = 45, [ENG_CY_BREP] = 390,
	[ENG_CY_LIMIT] = 10, [ENG_CY_SEND] = 8, [ENG_CY_BLEND] = 50, [ENG_CY_LR2] = 100,
	[ENG_CY_LR4] = 120, [ENG_CY_OVERHEAD] = 339, [ENG_CY_VOICE] = 95, [ENG_CY_RESAMPLE] = 225,
	[ENG_CY_XFADE] = 152, [ENG_CY_CUT] = 10, [ENG_CY_SHIFT] = 245, [ENG_CY_SHIFT2] = 165,
	[ENG_CY_GRAIN] = 270, [ENG_CY_WARP] = 10, [ENG_CY_GSRC] = 3, [ENG_CY_PAD] = 320,
	[ENG_CY_PLUCK] = 155, [ENG_CY_HARM] = 300, [ENG_CY_SARP] = 78, [ENG_CY_LANE] = 2,
	[ENG_CY_LBIND] = 1, [ENG_CY_FOLLOW] = 3, [ENG_CY_GSPR] = 20,
	/* live input: the stock udc_nrf's ISO OUT path (~4 thread wake-ups a 1 ms packet, ~18 % of
	 * the CPU measured by Ryan Gilmore for ISO IN; OUT unmeasured): USB, checked at the cue
	 */
	[ENG_CY_USB] = 240, [ENG_CY_LIVE] = 80,
	[ENG_CY_BTAPE] = 60, [ENG_CY_BCRUSH] = 50, [ENG_CY_BWASH] = 130,
	/* 0.16.3 estimate (host model, the M4 listing): the upsampler, 8 MACs a channel per 24 kHz
	 * frame and the loads; VDEC a lo-fi stem's decode (the host model: 65 cycles a frame for 4
	 * stems at 24 kHz, test_lofi)
	 */
	[ENG_CY_UP] = 16, [ENG_CY_VDEC] = 16,
	/* a USB-MIDI clock: ~110 us of the stock driver's thread wake-ups a message (measured by
	 * Wakes for MIDI in), 80 a second at 200 BPM: 12 cycles a frame (+ the fit, < 1)
	 */
	[ENG_CY_MIDI] = 12,
};

/* Each instance's default knobs (u8): what a node without a chain record starts with. */
static const uint8_t fx_def[ENG_FX_N][ENG_KNOBS] = {
	FILT_DEF, FILT_DEF, FILT_DEF, FILT_DEF, FILT_DEF, COLOR_DEF, COLOR_DEF,
	{170, 149, 128, 160, 0, 0, 0, 0, 255}, /* echo-verb: feedback 0.68, 3.7 kHz, half smeared, 230 ms */
	{128, 128, 128, 0, 0, 0, 0, 0, 255},   /* auto-wah: follower, 50 ms release */
	{128, 77, 0, 0, 0, 0, 0, 0, 255},      /* duck: depth 1/2, ~130 ms, key slot 1 */
	{191, 0, 0, 0, 0, 0, 0, 0, 255},       /* beat repeat: 1/4 beat, until released */
	{191, 64, 0, 0, 0, 0, 0, 0, 255},      /* whammy: +12 st, 250 ms glide, shifted only */
	{191, 64, 0, 0, 0, 0, 0, 0, 255},
	{192, 128, 138, 89, 64, 128, 0, 0, 153}, /* granular: speed 1, 120 ms, spread 0.35, fb 0.25, open, mix 0.6 */
};

/* Role default macros, in the song header's macro record format: drums dark -> broken,
 * bass warm, other (instrument) wash -> lift, vocals wash -> throw: the wash is the send to the
 * echo-verb. No target is on granular (it left the chains: the granular mode has it).
 */
static const uint8_t mac_def[4][25] = {
	{0x00, 0x48, 1, 0, 179, 128, 41, 0x04, 0, 102, 204, 38, 115,
	 0x01, 2, 64, 255, 0, 165, 0x80, 4, 217, 255, 191, 64},
	{0x00, 0x48, 1, 0, 204, 128, 31, 0x01, 0, 0, 255, 0, 128,
	 0x05, 0, 128, 255, 0, 77, 0x44, 2, 179, 255, 0, 51},
	{0x00, 0x40, 2, 0, 179, 0, 230, 0xC0, 0, 0, 0, 0, 0,
	 0x44, 2, 77, 255, 0, 153, 0x05, 0, 153, 255, 0, 102},
	{0x00, 0x40, 2, 0, 179, 0, 217, 0xC0, 0, 0, 0, 0, 0,
	 0x44, 2, 51, 255, 0, 204, 0x48, 1, 191, 255, 128, 201},
};

static int inst_type(int id)
{
	return id <= ENG_FX_FM ? NT_FILTER
	       : id <= ENG_FX_COLOR2 ? NT_COLOR
	       : id == ENG_FX_VERB ? NT_SPACE
	       : id == ENG_FX_WAH ? NT_WAH
	       : id == ENG_FX_GRAIN ? NT_GRAIN
	       : id >= ENG_FX_SHIFT ? NT_WHAMMY
				  : NT_EMPTY;
}

/* The node of slot n holding instance id, -1 = none. */
static int inst_node(const struct eng *e, int n, int id)
{
	for (int k = 0; n >= 0 && n < ENG_SLOTS && k < 4; k++) {
		if (e->slot[n].ninst[k] == id && e->fx[id].tgt == n) {
			return k;
		}
	}
	return -1;
}

/* Node k's instance on slot n: the one it holds, else the one it would take (a free one of a
 * pool first: color, whammy); -1 = none (empty).
 */
static int node_inst(const struct eng *e, int n, int k)
{
	const struct eng_slot *s = &e->slot[n];
	int t = s->ntype[k];

	if (s->ninst[k] >= 0 && e->fx[s->ninst[k]].tgt == n) {
		return s->ninst[k];
	}
	if (t == NT_COLOR || t == NT_WHAMMY) { /* one on this slot free of a node, else a free one */
		int a = t == NT_COLOR ? ENG_FX_COLOR : ENG_FX_SHIFT;

		for (int id = a; id <= a + 1; id++) {
			if (e->fx[id].tgt == n && inst_node(e, n, id) < 0) {
				return id;
			}
		}
		return e->fx[a].tgt < 0 || e->fx[a + 1].tgt >= 0 ? a : a + 1;
	}
	return t == NT_FILTER ? ENG_FX_F1 + n
	       : t == NT_SPACE ? ENG_FX_VERB
	       : t == NT_WAH   ? ENG_FX_WAH
	       : t == NT_GRAIN ? ENG_FX_GRAIN
				  : -1;
}

static int fx_cost(const struct eng *e, int id, const float *k)
{
	if (id <= ENG_FX_FM) {
		int m = (int)(k[4] * 255.0f + 0.5f);

		return e->cfg.cost[m == FX_SCOOP ? ENG_CY_SCOOP : m == FX_MIDS ? ENG_CY_MIDS
									  : ENG_CY_FILTER];
	}
	if (id == ENG_FX_SHIFT || id == ENG_FX_SHIFT2) {
		return e->cfg.cost[ENG_CY_SHIFT] + (fx_shift_iv2(k[2]) ? e->cfg.cost[ENG_CY_SHIFT2] : 0);
	}
	if (id == ENG_FX_GRAIN) {
		return e->cfg.cost[ENG_CY_GRAIN] + (e->gcap ? e->cfg.cost[ENG_CY_GSRC] : 0);
	}
	if (id <= ENG_FX_COLOR2 && k[4] > 0.0f) {
		return e->cfg.cost[ENG_CY_COLOR] + 15; /* its noise: a level and a draw a frame */
	}
	return e->cfg.cost[id <= ENG_FX_COLOR2 ? ENG_CY_COLOR
			  : id == ENG_FX_VERB ? ENG_CY_VERB
			  : id == ENG_FX_WAH	? ENG_CY_WAH
			  : id == ENG_FX_DUCK   ? ENG_CY_DUCK
						: ENG_CY_BREP];
}

static bool bus_on(const struct eng *e)
{
	bool on = e->fx[ENG_FX_VERB].tgt == ENG_TGT_SEND;

	for (int n = 0; n < ENG_SLOTS; n++) {
		on |= e->slot[n].send > 0.0f || e->slot[n].sendv > 0.0f;
	}
	return on;
}

int eng_hs(const struct eng *e)
{
	bool any = false;

	if (!e->cfg.half || e->lv.vn >= 0) {
		return 0;
	}
	for (int n = 0; n < ENG_VOICES; n++) {
		const struct eng_voice *v = &e->voice[n];

		if (v->tl < 0 || v->hold) {
			continue;
		}
		if (!v->sh) {
			return 0;
		}
		any = true;
	}
	return any;
}

/* A cost of what renders at the engine's rate, at rate shift h: each item halved (rounded
 * up) on its own, so the studio's admission, item by item, adds the same numbers.
 */
static int rc(int c, int h)
{
	return (c + h) >> h;
}

/* the lead song has the tape bed (its header byte 504: the studio sets it on a lo-fi song) */
static bool bed_on(const struct eng *e)
{
	return e->lead >= 0 && e->tl[e->lead].used && e->tl[e->lead].song.hiss;
}

/* A voice reads a bake: the wash is up (or on its way up or down). */
static bool bk_up(const struct eng *e)
{
	for (int i = 0; i < ENG_VOICES; i++) {
		if (e->voice[i].tl >= 0 && e->voice[i].bk) {
			return true;
		}
	}
	return false;
}

/* The band bank is run: on, and not a baked wash's ring at rest (bk_mix) with no voice on a bake
 * (a stem's first voice onto one is asked for with the ring it starts).
 */
static bool bank_runs(const struct eng *e)
{
	return e->gr.bon && (!e->gr.bidle || bk_up(e));
}

/* The band bank's shedding ladder: less of it where a refusal would be shown. The steps down, in
 * the order they are least heard: the bands at 12 kHz, then 8 of the 10 bands, then 5 (the
 * quietest let go first; fx_bank_shed). The model: of ENG_BANK_CY about half is the bands, 10 a
 * band, half of that at 12 kHz less the lines between the samples; a band let go counts until it
 * has faded out (bank.live: FX_BANK_FADE blocks, 30 ms), so the first step's 40 are free at once
 * and the next two's 10 and 15 a fade later (lad_fit: the asker waits for them). The last step is
 * a washed stem's crossfade's alone: no band driven and the wet faded out with them, the bank then
 * neither run nor counted, until the crossfade is over and the cap has room for it again.
 */
static bool fits(struct eng *e, int more);

static const struct {
	uint8_t half, bands;
} lad_tab[LAD_N] = {{0, FX_BANK_N}, {1, FX_BANK_N}, {1, 8}, {1, 5}, {1, 0}};

#define LAD_BACK   (FX_BANK_FADE + ENG_MS(10)) /* a step back up: a band fade and 10 ms after the last step either way, and if it fits */
#define LAD_HAND   ENG_MS(500)   /* ... not while the wash's fader moved this lately: its rest, a move's crossfade and a hand's next move */
#define LAD_GUARD  ENG_MS(10000) /* ... after the CPU guard took one (the model said it fit) */

static int lad_cy(bool half, int live)
{
	if (!live) {
		return 0; /* (not run: gr_bank) */
	}
	return ENG_BANK_CY - (half ? 40 : 0) - (FX_BANK_N - live) * (half ? 5 : 10);
}

/* The bank as it runs: its driven bands, and those let go that still ring. */
static int bank_cy(const struct eng *e)
{
	int drv = __builtin_popcount(e->bank.drv);

	return lad_cy(e->bank.half, e->bank.live > drv ? e->bank.live : drv);
}

static void lad_set(struct eng *e, int step)
{
	e->gr.lad = (uint8_t)step;
	fx_bank_shed(&e->bank, lad_tab[step].half, lad_tab[step].bands);
}

/* A step down, if the bank runs and has one left above step last. */
static bool lad_down(struct eng *e, int last)
{
	if (!bank_runs(e) || e->gr.lad >= last) {
		return false;
	}
	lad_set(e, e->gr.lad + 1);
	e->gr.lad_at = e->blk;
	return true;
}

/* The cap has room, after as many steps down the ladder as it takes. No room yet, but there will
 * be once the bands let go have faded out: gr.lad_wait, and the asker tries again then.
 */
static bool lad_fading(const struct eng *e)
{
	return bank_runs(e) && e->bank.live > __builtin_popcount(e->bank.drv);
}

static bool lad_faded(struct eng *e)
{
	return bank_runs(e) && fits(e, lad_cy(e->bank.half, __builtin_popcount(e->bank.drv)) - bank_cy(e));
}

static bool lad_fit(struct eng *e, int last)
{
	/* the whole ladder would not do: none of it is taken */
	if (!cpu_ok(e) && bank_runs(e) && e->gr.lad < last &&
	    !fits(e, lad_cy(lad_tab[last].half, lad_tab[last].bands) - bank_cy(e))) {
		e->gr.lad_wait = false;
		return cpu_ok(e);
	}
	while (!cpu_ok(e) && !lad_faded(e) && lad_down(e, last)) {
	}
	e->gr.lad_wait = !cpu_ok(e) && lad_faded(e);
	return cpu_ok(e);
}

/* Per block: a step back up once the last step is LAD_BACK old, no washed stem is crossfading
 * or going in place, no wash move or song speed is on its way, the wash's fader has not moved
 * for LAD_HAND and the cap has room for it. A rung at a time, with the ring at rest (the wash
 * down) too: when it starts again it climbs from where the ladder is. The bank off: all of it.
 */
static void lad_tick(struct eng *e)
{
	int up = e->gr.lad - 1;

	if (e->gr.lad_dev && !lad_fading(e)) { /* a device that waited for the bands let go */
		e->gr.lad_dev = false;
		gr_apply(e);
	}
	if (!e->gr.bon) { /* (the guard's rung outlives the bank going off: gr_devs brings it back there) */
		if (e->gr.lad) {
			lad_set(e, 0);
		}
		e->gr.lad_min = (int32_t)(e->blk - e->gr.lad_hold) < 0 ? e->gr.lad_min : 0;
	}
	if (!e->gr.lad || (int32_t)(e->blk - e->gr.lad_at) < (int32_t)LAD_BACK) {
		return;
	}
	if (e->bk.st || e->bpm_steps || (bk_n(e) && e->blk - e->bk.fat < LAD_HAND)) {
		return; /* (a wash move or a song speed on its way: the step was taken for where it lands) */
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if ((e->slot[n].vb >= 0 && e->slot[n].xown == X_BAKE) || (e->bk.dip | e->spd_dip) >> n & 1u) {
			return; /* (in place: the step taken for the level, the speed's tracks it goes to) */
		}
	}
	if (up < e->gr.lad_min) { /* the guard's rung: a wash move takes the ring out below it and back to it, no further */
		if ((int32_t)(e->blk - e->gr.lad_hold) < 0) {
			return;
		}
		e->gr.lad_min = 0;
	}
	if (!bank_runs(e) || fits(e, lad_cy(lad_tab[up].half, lad_tab[up].bands) - bank_cy(e))) {
		lad_set(e, up);
		e->gr.lad_at = e->blk;
	}
}

/* A pan mover pans slot n: one is on and the slot reads a bake (asked for: any slot may). */
static bool mov_pans(const struct eng *e, int n)
{
	const struct eng_slot *s = &e->slot[n];
	bool pan = false;

	for (int i = 0; i < ENG_MOVERS; i++) {
		pan = pan || (e->mv[i].on && e->mv[i].target == ENG_MT_PAN);
	}
	return pan && (e->mv_ask || (s->va >= 0 && e->voice[s->va].bk) || (s->vb >= 0 && e->voice[s->vb].bk));
}

int eng_fx_cycles(const struct eng *e)
{
	int h = eng_hs(e);
	int c = e->cfg.cost[ENG_CY_LIMIT] + (bus_on(e) ? rc(e->cfg.cost[ENG_CY_SEND], h) : 0) +
		(h ? e->cfg.cost[ENG_CY_UP] : 0);

	for (int id = 0; id < ENG_FX_N; id++) {
		c += e->fx[id].tgt >= 0 ? rc(fx_cost(e, id, e->fx[id].k), h) : 0;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		c += e->slot[n].sc ? rc(e->cfg.cost[e->slot[n].sc], h) : 0;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		c += e->slot[n].pan != 0.0f || mov_pans(e, n) ? rc(ENG_PAN_CY, h) : 0;
	}
	c += bank_runs(e) ? bank_cy(e) : 0; /* 24 kHz at either rate */
	c += bed_on(e) ? rc(ENG_BED_CY, h) : 0;
	/* the chord sound and the lanes run at 48 kHz / per block at either rate */
	return c + chord_cost(e) + lane_cost(e) +
	       (e->tape != TAPE_OFF ? rc(e->cfg.cost[ENG_CY_BTAPE + e->brk.st], h) : 0);
}

/* Voice n's cycles by state (the cost table) at rate shift h. A cut slot's voices skip
 * rendering once silent (voice_skip), so they cost CUT; a queued switch costs nothing until it
 * fires. At 24 kHz each is halved but for its decode share (VDEC).
 */
static int voice_cost(const struct eng *e, int n, int h)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_slot *s = vslot(e, v);
	const uint16_t *cy = e->cfg.cost;

	if (v->tl < 0 || v->hold) {
		return 0;
	}
	/* the slot an admitted chord replaces counts as cut from the admission: the strike that
	 * cuts it waits on its grid point, and until then the chord sounds nothing
	 */
	bool cut = s->mute.tgt == 0.0f || (e->ch.xs == v->slot && !s->cut && pending_on(e, A_CHORD, -1));

	/* (a wash move in place cuts the stem for some blocks: it counts as where it lands, so what
	 * is asked meanwhile is asked for the move's end)
	 */
	cut = cut && !(e->bk.dip >> v->slot & 1u && !s->cut && !s->setup && !e->gr.hold);

	if (cut && !v->br && !(e->ch.on && ch_stem(e->ch.type) && e->ch.csrc == v->slot)) {
		return rc(cy[ENG_CY_CUT], h); /* (a stem chord's source renders: its tap is before the cut) */
	}
	uint64_t inc = s->half ? inc_cnt(e, v->tl) >> 1 : inc_cnt(e, v->tl);
	int c = inc == (uint64_t)1 << 32 ? cy[ENG_CY_VOICE] : cy[ENG_CY_RESAMPLE]; /* a braking voice too */

	c = s->vb >= 0 && !e->voice[s->vb].hold ? c + cy[ENG_CY_XFADE] - cy[ENG_CY_VOICE] : c;
	/* at 24 kHz the render halves; the decode (a lo-fi stem's stored frames) does not */
	int d = cy[ENG_CY_VDEC] < c ? cy[ENG_CY_VDEC] : c;

	c = h ? rc(c - d, h) + d : c;
	/* a mono stem decodes one channel: half its decode (VDEC a 24 kHz stem's; x 2 at 48) */
	c -= v->mono ? cy[ENG_CY_VDEC] >> v->sh : 0;
	return c > 0 ? c : 0;
}

int eng_fx_budget(const struct eng *e)
{
	int h = eng_hs(e);
	int c = ENG_CPU_FRAME * e->cfg.budget_pct / 100 - e->cfg.cost[ENG_CY_OVERHEAD] - read_cost(e) -
		(e->jam.ar ? ENG_MREC_CY : 0) -
		(e->lv.armed && (e->lv.cued || e->lv.vn >= 0) ? e->cfg.cost[ENG_CY_USB] : 0) -
		(e->lv.vn >= 0 ? e->cfg.cost[ENG_CY_LIVE] : 0) - (e->ck.on ? e->cfg.cost[ENG_CY_MIDI] : 0);

	for (int n = 0; n < ENG_VOICES; n++) {
		c -= voice_cost(e, n, h);
	}
	return c;
}

bool eng_guard_step(struct eng_guard *g, uint32_t cyc)
{
	const uint32_t lim = (uint32_t)ENG_CPU_FRAME * ENG_BLOCK / 10 * 9 * ENG_GUARD_N;
	uint32_t *w = &g->win[g->n++ % ENG_GUARD_N];

	g->sum += cyc - *w;
	*w = cyc;
	if (g->quiet) {
		g->quiet--;
		return false;
	}
	if (g->n >= ENG_GUARD_N && g->sum > lim) {
		g->quiet = 10;
		return true;
	}
	return false;
}

bool eng_late_step(struct eng_late *l, uint32_t now_ms)
{
	/* this one is the N-th inside the window when the (N-1)-th last one is */
	bool shed = l->n >= ENG_LATE_N - 1 &&
		    now_ms - l->at[(l->n - (ENG_LATE_N - 1)) % ENG_LATE_N] <= ENG_LATE_MS;

	l->at[l->n % ENG_LATE_N] = now_ms;
	l->n = shed ? 0 : l->n + 1;
	return shed;
}

/* A request is `over` cycles a frame over the cap: the model's total as asked, kept for the
 * read-out of the refusal that follows (struct eng_nk).
 */
static void nk_over(struct eng *e, int over)
{
	int ask = ENG_CPU_FRAME * e->cfg.budget_pct / 100 + over;

	e->nk.over = (uint16_t)(ask < 4095 ? ask : 4095);
}

/* What c cycles a frame of the cost table come to at the mix's rate (eng_fx_cycles counts an
 * engaged effect, the send bus and a split so: admission asks for the same).
 */
static int at_rate(const struct eng *e, int c)
{
	return rc(c, eng_hs(e));
}

/* The model's cycles over the cap (<= 0: it holds); with a tempo step on its way the dearer of
 * now and where it lands.
 */
static int cy_over(struct eng *e)
{
	int now = eng_fx_cycles(e) - eng_fx_budget(e), to;

	e->land = e->bpm_steps != 0;
	to = eng_fx_cycles(e) - eng_fx_budget(e);
	e->land = false;
	return to > now ? to : now;
}

/* The CPU cap holds with `more` cycles a frame on top of the model: a request's check (a
 * refusal's number is kept for its nack).
 */
static bool fits(struct eng *e, int more)
{
	int over = cy_over(e) + more;

	if (over > 0) {
		nk_over(e, over);
	}
	return over <= 0;
}

/* The same as a probe: nothing was asked for, nothing is kept (a slot waiting to come back). */
static bool room(struct eng *e)
{
	return cy_over(e) <= 0;
}

/* The CPU cap holds (after a tentative change). */
static bool cpu_ok(struct eng *e)
{
	return fits(e, 0);
}

/* ---- live input (struct eng_live) ---- */

/* The stream's CPU in the budget (armed), or a refusal: tried again each second. */
static void live_arm(struct eng *e, bool loud)
{
	struct eng_live *L = &e->lv;

	L->armed = true;
	if (!cpu_ok(e)) {
		L->armed = false;
		L->refused++;
		L->retry = e->blk + ENG_MS(1000);
		if (loud) {
			e->refusals++;
			nack(e, ENG_NK_CPU);
		}
	}
}

/* The live slot fades out (2 ms), then hands its voice back. */
static void live_release(struct eng *e)
{
	e->lv.to = -1;
	live_fade(&e->lv.l);
}

/* At once (a replay's fresh start): silent from here, the voice back once the USB side is out. */
static void live_drop(struct eng *e)
{
	struct eng_live *L = &e->lv;

	L->cued = false;
	L->drop = -1;
	if (L->vn >= 0) {
		live_stop(&L->l);
		L->slot = L->to = -1;
		L->freeing = true;
	}
}

bool eng_live_take(struct eng *e, int n)
{
	struct eng_live *L = &e->lv;
	struct eng_slot *s = &e->slot[n];
	int vn = -1;

	if (!L->armed || L->freeing || s->vb >= 0 || (s->va >= 0 && L->drop >= 0)) {
		nack(e, ENG_NK_STATE);
		return false;
	}
	if (L->vn >= 0 && L->slot == n && L->to == n) {
		return true;
	}
	if (L->vn < 0) {
		for (int i = 0; i < ENG_VOICES - 2 && vn < 0; i++) { /* never 7-8 (the master record's) */
			vn = e->voice[i].tl < 0 ? i : -1;
		}
		if (vn < 0) {
			e->refusals++;
			nack(e, ENG_NK_VOICE);
			return false;
		}
		L->vn = (int8_t)vn;
		/* the take replaces the slot's stem (it goes in 5 ms: not counted) at no more than a
		 * stem's cost; over the budget all the same (the mix was), the guard's order sheds
		 */
		int over = eng_fx_cycles(e) - eng_fx_budget(e) - (s->va >= 0 ? voice_cost(e, s->va, eng_hs(e)) : 0);

		while (over > 0) {
			int c = cpu_shed(e, false);

			if (!c) {
				break;
			}
			over -= c;
		}
		struct eng_voice *v = &e->voice[vn];

		live_start(&L->l, (int16_t *)v->blk[v->ncache - LIVE_JB_BLKS], e->cfg.live_hz);
		L->slot = (int8_t)n;
	} else {
		live_fade(&L->l); /* a move: out here, in there */
	}
	L->to = (int8_t)n;
	if (s->va >= 0) { /* the stored source goes: a 5 ms fade, then its voice is free */
		struct eng_voice *v = &e->voice[s->va];

		if (e->playing && !e->tg.left && e->tg.v >= 1.0f) {
			L->drop = s->va;
			L->drop_at = e->blk;
			v->ufd = -1.0f / 240.0f;
		} else { /* the transport is down (or moving): it is silent, or nearly */
			voice_free(e, s->va);
			s->va = -1;
		}
	}
	return true;
}

/* Once a block, before rendering: admission retries, the fades' ends, the claim. */
static void live_step(struct eng *e)
{
	struct eng_live *L = &e->lv;

	if (L->want && !L->armed && (int32_t)(e->blk - L->retry) >= 0) {
		live_arm(e, false);
	}
	if (L->drop >= 0) {
		struct eng_voice *v = &e->voice[L->drop];

		v->ufd = -1.0f / 240.0f; /* an underrun's recovery would fade it back in */
		if (v->uf <= 0.0f || e->blk - L->drop_at > ENG_MS(10)) {
			for (int n = 0; n < ENG_SLOTS; n++) {
				e->slot[n].va = e->slot[n].va == L->drop ? -1 : e->slot[n].va;
			}
			voice_free(e, L->drop);
			L->drop = -1;
		}
	}
	if (L->vn >= 0 && !L->freeing && L->to != L->slot && live_silent(&L->l)) {
		if (L->to < 0) {
			live_drop(e);
		} else {
			L->slot = L->to;
			live_resume(&L->l);
		}
	}
	if (L->freeing && live_idle(&L->l)) {
		L->vn = -1;
		L->freeing = false;
	}
	if (L->vn >= 0 && !L->freeing) {
		live_claim(&L->l, L->now);
	}
}

/* A chain reload's params for an instance that stays engaged: they glide over a beat. */
static void knobs_glide(struct eng *e, int id, const uint8_t *p)
{
	struct eng_inst *x = &e->fx[id];
	uint64_t beat = beat_or_nominal(e) >> 32;

	for (int i = 0; i < ENG_KNOBS; i++) {
		x->kt[i] = (float)p[i] / 255.0f;
	}
	x->k[4] = x->kt[4]; /* a mode never glides */
	x->kleft = (uint32_t)(beat / ENG_BLOCK);
	x->kleft = x->kleft ? x->kleft : 1;
}

/* Latch instance id on tgt (by: the slot whose macro asks, BY_CHAIN a chain load, -1 from
 * outside; node: the chain node asking, -1 = the slot's first free node of its type). A busy
 * instance never moves; over the budget is refused.
 */
static bool latch(struct eng *e, int id, int tgt, int by, int node)
{
	struct eng_inst *x = &e->fx[id];
	const uint8_t *kb = fx_def[id];
	float k[ENG_KNOBS];

	e->nk.over = 0; /* refused from here on: busy, unless the cap says so below (nack_) */
	if (x->guard || (id == ENG_FX_GRAIN && win_busy(e))) {
		return false; /* the CPU guard's: out until bypassed; the wash holds its window */
	}
	if (tgt < ENG_SLOTS && node < 0 && inst_type(id) != NT_EMPTY) {
		for (int i = 0; i < 4 && node < 0; i++) {
			int h = e->slot[tgt].ninst[i];

			node = e->slot[tgt].ntype[i] == inst_type(id) &&
				       (h < 0 || h == id || e->fx[h].tgt != tgt) ? i : -1;
		}
	}
	if (x->tgt == tgt) {
		if (by == BY_CHAIN && node >= 0) {
			knobs_glide(e, id, e->slot[tgt].nparam[node]);
		}
		if (!(x->on && x->by == BY_CHAIN)) {
			x->by = (int8_t)by;
		}
		x->on = true;
		if (node >= 0) {
			e->slot[tgt].ninst[node] = (int8_t)id;
		}
		return true;
	}
	if (x->tgt >= 0 && x->tgt < ENG_SLOTS && x->tgt != tgt && id >= ENG_FX_FM && id != ENG_FX_BREP &&
	    e->slot[x->tgt].cut && (x->by == BY_CHAIN || x->by == x->tgt)) {
		struct eng_slot *o = &e->slot[x->tgt]; /* a cut slot's: it lets go at once (it is silent) */

		for (int i = 0; i < 4; i++) {
			o->ninst[i] = o->ninst[i] == id ? -1 : o->ninst[i];
		}
		o->stolen = true;
		x->tgt = x->by = -1;
		x->on = x->guard = false;
		x->egn = 0;
		x->kleft = 0;
	}
	if (x->tgt >= 0 || (id < ENG_FX_FM && tgt != id)) {
		return false;
	}
	if (node >= 0) {
		kb = e->slot[tgt].nparam[node];
	}
	for (int i = 0; i < ENG_KNOBS; i++) {
		k[i] = (float)kb[i] / 255.0f;
	}
	int extra = tgt == ENG_TGT_SEND && !bus_on(e) ? e->cfg.cost[ENG_CY_SEND] : 0;

	if (id == ENG_FX_GRAIN) { /* the node's capture source and texture (chain bytes 44, 45) */
		uint8_t c = node >= 0 ? e->slot[tgt].ch[44] : 0;

		e->gcap = c <= 5 ? c : 0;
		e->grain.tex = node >= 0 ? e->slot[tgt].ch[45] : 0;
	}
	if (!fits(e, at_rate(e, fx_cost(e, id, k)) + at_rate(e, extra))) {
		return false;
	}
	memcpy(x->k, k, sizeof(k));
	memcpy(x->kt, k, sizeof(k));
	x->kleft = 0;
	x->tgt = (int8_t)tgt;
	x->by = (int8_t)by;
	x->on = true;
	x->egn = 0;
	x->seq = ++e->fx_seq;
	if (node >= 0) {
		e->slot[tgt].ninst[node] = (int8_t)id;
	}
	switch (id) {
	case ENG_FX_COLOR:
	case ENG_FX_COLOR2: /* seeded per consumer */
		fx_color_init(&e->color[id - ENG_FX_COLOR], id == ENG_FX_COLOR ? 0x9E3779B9u
										 : 0x7F4A7C15u);
		break;
	case ENG_FX_VERB:
		fx_verb_init(&e->verb);
		e->bus_quiet = 0;
		break;
	case ENG_FX_WAH:
		fx_wah_init(&e->wah);
		break;
	case ENG_FX_DUCK:
		fx_duck_init(&e->duck);
		break;
	case ENG_FX_BREP:
		e->brp.lp[0] = e->brp.lp[1] = 0.0f;
		break;
	case ENG_FX_SHIFT:
	case ENG_FX_SHIFT2:
		fx_shift_init(&e->shift[id - ENG_FX_SHIFT]);
		break;
	case ENG_FX_GRAIN:
		if (e->cfg.pads == ENG_PAD_GRAIN && tgt == ENG_TGT_MASTER && !e->line.fill) {
			struct fx_grain *g = &e->grain; /* the mode: the rolling window as it is */

			memset(g->g, 0, sizeof(g->g));
			g->next = g->fill = 0;
			g->nfb = 0;
			g->xg = 1.0f;
			g->ic1 = g->ic2 = g->e0 = g->e1 = 0.0f;
			break;
		}
		fx_grain_reset(&e->grain); /* cfg.grain_mono: no longer used, the window is mono */
		e->line.fill = 0;          /* the window is granular's */
		break;
	default:
		fx_filter_init(&e->filt[id]);
		break;
	}
	return true;
}

bool eng_fx_latch(struct eng *e, int id, int tgt)
{
	if (id < 0 || id >= ENG_FX_N) {
		return false;
	}
	if (tgt < 0) {
		e->fx[id].on = false;
		return true;
	}
	e->nk.over = 0;
	if (tgt > ENG_TGT_SEND || (tgt == ENG_TGT_SEND && id != ENG_FX_VERB) ||
	    !latch(e, id, tgt, -1, -1)) {
		nack(e, ENG_NK_BUSY);
		return false;
	}
	return true;
}

/* A knob write; one that makes an engaged effect dearer (a filter mode, a 2nd interval, warp
 * off Hann) is admitted like a latch.
 */
static bool knob_set(struct eng *e, int id, int p, float v)
{
	struct eng_inst *x = &e->fx[id];

	if (x->tgt >= 0) {
		float k[ENG_KNOBS];

		memcpy(k, x->k, sizeof(k));
		k[p] = v;
		int more = at_rate(e, fx_cost(e, id, k)) - at_rate(e, fx_cost(e, id, x->k));

		if (more > 0 && !fits(e, more)) {
			return false;
		}
	}
	x->k[p] = v;
	x->kt[p] = v;
	return true;
}

bool eng_fx_knob(struct eng *e, int id, int p, uint8_t v)
{
	if (id < 0 || id >= ENG_FX_N || p < 0 || p >= ENG_KNOBS) {
		return false;
	}
	if (!knob_set(e, id, p, (float)v / 255.0f)) {
		nack(e, ENG_NK_CPU);
		return false;
	}
	return true;
}

bool eng_fx_fire(struct eng *e, int act, int n)
{
	const struct eng_inst *br = &e->fx[ENG_FX_BREP];
	const struct eng_inst *gr = &e->fx[ENG_FX_GRAIN];

	if (act == ENG_ACT_RECAP || act == ENG_ACT_FREEZE) {
		struct fx_grain *g = &e->grain;

		if (gr->tgt != n || !gr->on) {
			return false;
		}
		if (act == ENG_ACT_RECAP) {
			fx_grain_recap(g);
		} else { /* a toggle: frozen (or filling) -> live */
			g->frozen = !(g->frozen || g->fill);
			g->fill = 0;
		}
		return true;
	}
	if (act < ENG_ACT_RETRIG) {
		return false; /* the spring's knock and crash: retired with it */
	}
	if (br->tgt != n || !br->on) {
		return false;
	}
	if (act == ENG_ACT_RETRIG && e->brp.slot == n) {
		e->brp.retrig = true; /* at the next wrap, from the playhead */
		return true;
	}
	return br_start(e, n, br_ex(br->k[0]), act == ENG_ACT_STUTTER ? 2 : br_max(br->k[8]),
			act == ENG_ACT_STUTTER);
}

/* ---- the granular mode (engine.h, struct eng gr) ---- */

#define GR_BOTTOM 6 /* the macro's bottom zone, of 255 (2 %) */

static void gr_reset(struct eng *e)
{
	static const uint8_t def[4] = {255, 0, 128, 0}; /* the newest audio, dry, mid size, no ring */

	memset(&e->gr, 0, sizeof(e->gr));
	memcpy(e->gr.v, def, sizeof(def));
	e->gr.bkey = 0xFF;
	e->gr.mark = -1;
	fx_bank_init(&e->bank);
	bk_reset(e);
}

/* The default map (engine.h ENG_GM_*; the studio's GRAIN_MAP_DEF). Faders: the playhead; the
 * granulate macro (from a light echo of short grains at the song's speed to the wash: the mix
 * over the lower half, the size up to 0.79 s (4 grains at once: about 5 new ones a second), the
 * scan down to a sixth of the song's speed, spread (below the shimmer: no grain jumps up),
 * from 3/8 of the travel keep, and over the upper half feedback, the echo-verb coming in and
 * darker, 1 grain in 4 reversed and drift); tone (rests at its center: low-pass below,
 * high-pass above); ring (the band
 * bank: its wet over the lower half, decay, waves over the upper half). Actions: stutter (20 ms
 * grains, no spread, fed back, all wet), ring swell (the bank all wet at a long decay), crush
 * (tape color's drive and bit crush).
 */
#define GM_NO 0xFF, 0, 0, 0
static const uint8_t gm_def[ENG_GM_N][ENG_GM_REC] = {
	{1, ENG_GP_HEAD, 0x00, 0, 255, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO},
	{1, ENG_GP_MIX, 0x10, 0, 255, ENG_GP_SIZE, 0x00, 77, 242, ENG_GP_SCAN, 0x00, 255, 46,
	 ENG_GP_SPREAD, 0x00, 0, 199, ENG_GP_FEEDBACK, 0x20, 0, 128, ENG_GP_VERB, 0x20, 0, 166,
	 ENG_GP_REV, 0x20, 0, 64, ENG_GP_DRIFT, 0x20, 0, 128, ENG_GP_VERB + 2, 0x20, 149, 90,
	 ENG_GP_KEEP, 0xF0, 0, 217},
	{3, ENG_GP_TONE, 0x00, 128, 255, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO},
	{1, ENG_GP_BANK + ENG_BK_WET, 0x10, 0, 230, ENG_GP_BANK + ENG_BK_DECAY, 0x00, 77, 242,
	 ENG_GP_BANK + ENG_BK_WAVES, 0x20, 0, 204, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO},
	{1, ENG_GP_SIZE, 0, 0, 38, ENG_GP_SPREAD, 0, 0, 0, ENG_GP_FEEDBACK, 0, 0, 217, ENG_GP_MIX, 0, 0, 255,
	 ENG_GP_SCAN, 0, 0, 255, ENG_GP_REV, 0, 0, 0, ENG_GP_DRIFT, 0, 0, 0, ENG_GP_DENS, 0, 0, 109,
	 ENG_GP_OCT, 0, 0, 0, ENG_GP_KEEP, 0, 0, 0},
	{1, ENG_GP_BANK + ENG_BK_WET, 0, 0, 255, ENG_GP_BANK + ENG_BK_DECAY, 0, 0, 250, GM_NO, GM_NO, GM_NO, GM_NO,
	 GM_NO, GM_NO, GM_NO, GM_NO},
	{1, ENG_GP_COLOR, 0, 0, 204, ENG_GP_COLOR + 2, 0, 0, 153, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO, GM_NO,
	 GM_NO, GM_NO},
};

static const uint8_t *gm_rec(const struct eng *e, int i)
{
	return e->cfg.gmac[i][0] & 1u ? e->cfg.gmac[i] : gm_def[i];
}

static float mvalue(const struct eng_mt *m, float v);

/* The values now: the defaults, then each fader's macro at its position, then the actions held
 * (and latched) at their to. A target that is not valid (param, zone, curve) is no target.
 */
static void gm_values(struct eng *e)
{
	static const uint8_t def[ENG_GP_N] = {255, 0, 128, 128, 0, 0, 128, 128, 153, 128, 0, 0, 64, 0, 64,
					      0, 0, 0, 255, 0, 170, 149, 128, 160, 255, 0, 0, 0, 109, 0};
	/* as mac_load's Z8: a zone in 1/8 of the travel */
	static const uint8_t z8[16][2] = {{0, 8}, {0, 4}, {4, 8}, {0, 2}, {2, 4}, {4, 6}, {6, 8}, {0, 6},
					  {2, 8}, {2, 6}, {0, 1}, {1, 8}, {4, 7}, {6, 7}, {7, 8}, {3, 8}};
	uint8_t *p = e->gr.p;

	memcpy(p, def, sizeof(def));
	for (int i = 0; i < ENG_GM_N; i++) {
		const uint8_t *r = gm_rec(e, i);
		bool act = i >= 4, bi = !act && r[0] & 2u;
		float v = act ? 0.0f : (float)e->gr.v[i] * (1.0f / 255.0f), sg = 1.0f;

		if (act && !((e->gr.act | e->gr.lat) >> (i - 4) & 1u)) {
			continue;
		}
		if (bi) { /* the center is from (a 2 % rest around it), the ends to and its mirror */
			sg = v < 0.5f ? -1.0f : 1.0f;
			v = clampf((2.0f * (v < 0.5f ? 0.5f - v : v - 0.5f) - 0.02f) * (1.0f / 0.98f), 0.0f, 1.0f);
		}
		for (int k = 0; k < ENG_GM_T; k++) {
			const uint8_t *b = r + 1 + 4 * k;
			struct eng_mt m = {.curve = b[1] & 15u, .t0 = (uint8_t)((z8[b[1] >> 4][0] * 255 + 4) / 8),
					   .t1 = (uint8_t)((z8[b[1] >> 4][1] * 255 + 4) / 8), .from = b[2], .to = b[3]};

			if (b[0] >= ENG_GP_N || m.curve > 5) {
				continue;
			}
			float x = act ? (float)b[3] : (float)b[2] + sg * (255.0f * mvalue(&m, v) - (float)b[2]);

			p[b[0]] = (uint8_t)(clampf(x, 0.0f, 255.0f) + 0.5f);
		}
	}
}

/* No room for what the mode asks: the dearest stem effect is taken back (it fades out as the
 * guard's does, and comes back as the guard's does: its macro's when the macro has been at its
 * bottom, never by itself) and the request waits for the fade, asked again every block. false:
 * every stem is dry, the request is refused.
 */
static int gr_stem_fx(const struct eng *e, bool *fading);
static int mt_inst(const struct eng *e, int n, const struct eng_mt *m, int *tgt);

static bool gr_take(struct eng *e)
{
	bool fading = false;
	int id = gr_stem_fx(e, &fading);

	if (id >= 0 && !fading) { /* one at a time: the next when this one's fade is over */
		e->fx[id].on = false;
		e->fx[id].guard = true;
		e->cpu_fades++;
		for (int n = 0; n < ENG_SLOTS; n++) {
			struct eng_slot *s = &e->slot[n];

			for (int i = 0; s->mout && i < s->nmt; i++) {
				int tgt, h = s->mt[i].kind == MT_BREP ? ENG_FX_BREP : mt_inst(e, n, &s->mt[i], &tgt);

				s->mno |= h == id ? (uint8_t)(1u << i) : 0u;
			}
		}
	}
	e->gr.wait = id >= 0 || fading;
	return e->gr.wait;
}

/* One of the master's effects the mode plays (tape color, the echo-verb): latched like any
 * latch while wanted, refused = the double flash and out until it is no longer wanted; let go
 * when not. Returns whether it is the mode's now.
 */
static bool gm_fx(struct eng *e, int id, bool want, bool *on, bool *ref)
{
	struct eng_inst *x = &e->fx[id];

	if (!want) {
		if (*on && x->tgt == ENG_TGT_MASTER) {
			x->on = false;
		}
		*on = *ref = false;
	} else if (!*on && !*ref) {
		e->nk.over = 0;
		do { /* (no room: the ring down its ladder, a step a try) */
			e->nk.over = 0;
			*on = (x->tgt < 0 || x->tgt == ENG_TGT_MASTER) && latch(e, id, ENG_TGT_MASTER, -1, -1);
		} while (!*on && e->nk.over && lad_down(e, LAD_LOW));
		if (!*on && lad_fading(e)) { /* the room may be a fade away: lad_tick asks again */
			e->gr.lad_dev = true;
		} else if (!*on && !gr_take(e)) { /* the stems are dry and it does not fit (or the guard holds it) */
			*ref = true;
			nack(e, ENG_NK_BUSY);
		}
	}
	*on = *on && x->tgt == ENG_TGT_MASTER; /* (taken by the CPU guard: gone) */
	return *on;
}

/* The fader values and the actions held to the sound. The mix leaving its bottom, or the
 * freeze, begins the interlude: the freeze stops the stems first (their cycles are the grains':
 * update_mutes, the model's CUT), then granular latches on the master like any latch; refused =
 * the double flash, and the mix stays out until it has been back at its bottom. The mix
 * back at its bottom with no freeze: granular lets go (20 ms), the song has played on.
 */
static void gr_devs(struct eng *e);

static void gr_apply(struct eng *e)
{
	struct eng_inst *x = &e->fx[ENG_FX_GRAIN];
	const uint8_t *p = e->gr.p;
	const uint8_t mb = 1u << ENG_GR_MACRO;

	if (bk_n(e)) { /* a song with a baked wash: its layer */
		bk_apply(e);
		return;
	}
	gm_values(e);
	bool up = p[ENG_GP_MIX] >= GR_BOTTOM;
	float m = (float)p[ENG_GP_MIX] * (1.0f / 255.0f);

	if (!up) {
		e->gr.ref &= (uint8_t)~mb;
	}
	up = up && !(e->gr.ref & mb);
	if (!e->gr.in && (e->gr.frz || up)) {
		bool hold = e->gr.hold;

		if (e->gr.frz) {
			e->gr.hold = true;
			update_mutes(e);
		}
		if (!latch(e, ENG_FX_GRAIN, ENG_TGT_MASTER, -1, -1)) {
			bool wait = !e->fx[ENG_FX_GRAIN].guard && !win_busy(e) && up && gr_take(e);

			e->gr.frz = false;
			e->gr.hold = hold;
			update_mutes(e);
			if (!wait) {
				e->gr.ref |= p[ENG_GP_MIX] >= GR_BOTTOM ? mb : 0;
				nack(e, ENG_NK_BUSY);
			}
			return;
		}
		e->gr.in = true;
		e->gr.lag = 0.0f;
		e->gr.lback = false;
	}
	if (e->gr.in && !e->gr.frz && !up) {
		gr_out(e, false);
	}
	if (!e->gr.in) {
		return;
	}
	gr_devs(e);
	e->grain.frozen = e->gr.frz;
	if (e->gr.frz && !e->gr.hold) {
		e->gr.hold = true;
		update_mutes(e);
	}
	x->k[0] = (float)p[ENG_GP_HEAD] * (1.0f / 255.0f);
	x->k[1] = (float)p[ENG_GP_PITCH] * (1.0f / 255.0f);
	x->k[2] = (float)p[ENG_GP_SIZE] * (1.0f / 255.0f);
	x->k[3] = (float)p[ENG_GP_SPREAD] * (1.0f / 255.0f);
	x->k[4] = (float)(p[ENG_GP_FEEDBACK] > 242 ? 242 : p[ENG_GP_FEEDBACK]) * (1.0f / 255.0f); /* (above: its hold) */
	x->k[5] = (float)p[ENG_GP_TONE] * (1.0f / 255.0f);
	x->k[8] = e->gr.frz ? 1.0f : m; /* frozen: the grains are all there is */
	memcpy(x->kt, x->k, sizeof(x->kt));
	x->kleft = 0;
}

/* The mode's devices from its values (gr.p): the band bank, tape color and the echo-verb on the master. */
static void gr_devs(struct eng *e)
{
	const uint8_t *p = e->gr.p;

	/* the band bank: on with its wet, while the grains are; admitted on its own. On a song with
	 * a baked wash down to the ladder's last rung: no band, so it is on and out, said with the
	 * flash once, and back by itself as the room allows (lad_tick), as when the wash took it out
	 */
	e->gr.bref = e->gr.bref && p[ENG_GP_BANK + ENG_BK_WET];
	if (!e->gr.bon && p[ENG_GP_BANK + ENG_BK_WET] && !e->gr.bref) {
		if (e->bank.w1 == 0.0f) {
			fx_bank_rest(&e->bank); /* (not heard since it went: from silence, at any rung, no band to fade first) */
		}
		e->gr.bon = true;
		if (e->gr.lad < e->gr.lad_min) {
			lad_set(e, e->gr.lad_min); /* the CPU guard's hold runs: not above its rung, the hand's ask too */
		}
		if (!lad_fit(e, bk_n(e) ? LAD_N - 1 : LAD_LOW)) {
			e->gr.bon = false;
			if (!gr_take(e)) {
				e->gr.bref = true;
				nack(e, ENG_NK_CPU);
			}
		} else if (!lad_tab[e->gr.lad].bands) {
			e->refusals++;
			nack(e, ENG_NK_CPU);
		}
	} else if (e->gr.bon && !p[ENG_GP_BANK + ENG_BK_WET]) {
		e->gr.bon = false;
	}
	/* tape color and the echo-verb on the master, after the grains */
	const uint8_t *c = p + ENG_GP_COLOR, *w = p + ENG_GP_VERB;

	if (gm_fx(e, ENG_FX_COLOR, c[0] || c[1] || c[2] || e->bk.cn, &e->gr.con, &e->gr.cref)) {
		struct eng_inst *y = &e->fx[ENG_FX_COLOR];

		for (int i = 0; i < 4; i++) {
			y->k[i] = y->kt[i] = (float)c[i] * (1.0f / 255.0f);
		}
		y->k[4] = y->kt[4] = (float)e->bk.cn * (1.0f / 255.0f); /* the baked wash's: its noise */
		y->kleft = 0;
	}
	if (gm_fx(e, ENG_FX_VERB, w[0], &e->gr.von, &e->gr.vref)) {
		struct eng_inst *y = &e->fx[ENG_FX_VERB];

		for (int i = 0; i < 4; i++) {
			y->k[i] = y->kt[i] = (float)w[1 + i] * (1.0f / 255.0f);
		}
		y->k[8] = y->kt[8] = (float)w[0] * (1.0f / 255.0f);
		y->kleft = 0;
	}
}

/* The mode's layer latched or let go (two clean Function taps). On: the faders wait for a
 * move, as at a Function press. Off: the actions held end, as at a Function release; the
 * volumes wait for their faders (the home pickup, set where the Function layer ends).
 */
static void gr_latch(struct eng *e, bool on)
{
	e->gr.layer = on;
	e->flash_fire = e->blk + ENG_MS(40);
	if (on) {
		fn_enter(e);
		return;
	}
	for (int n = 0; n < ENG_GM_N - 4; n++) {
		punch_key(e, n, false);
	}
}

/* An action on the interlude (from punch(): the press and the release on the snap grid, a
 * gesture loop's too): its targets jump to their to while it is held; a latched one (its
 * record's flags bit 1) is toggled by the press. Outside an interlude: the double flash. What
 * it turns on (the bank, tape color, the echo-verb) is admitted in gr_apply.
 */
static void gr_act(struct eng *e, int n, bool on)
{
	uint8_t bit = (uint8_t)(1u << n);
	bool lat = n < ENG_GM_N - 4 && gm_rec(e, 4 + n)[0] & 2u;

	if (n >= ENG_GM_N - 4 || (!on && (lat || !(e->gr.act & bit)))) {
		return;
	}
	if (on && !e->gr.in) {
		nack(e, ENG_NK_EMPTY);
		return;
	}
	if (lat) {
		e->gr.lat ^= bit;
	} else {
		e->gr.act = (uint8_t)(on ? e->gr.act | bit : e->gr.act & ~bit);
	}
	e->flash_fire = e->blk + ENG_MS(40);
	/* applied in gr_step, before the block's effects are set: an action that lands on the snap
	 * grid comes from inside the mix, and what it latches there would run a block unset
	 */
	e->gr.wait = true;
}

/* Granular lets go of the master (20 ms): the actions off, the freeze and its marker gone; a
 * macro still up stays out until it has been back at its bottom. back: the freeze's return, the
 * lead song jumps to the marker (a loop moves with it), as a hot cue does. The stems the freeze
 * stopped come back in gr_step.
 */
static void gr_out(struct eng *e, bool back)
{
	struct eng_tl *t = e->lead >= 0 ? &e->tl[e->lead] : NULL;
	struct eng_inst *x = &e->fx[ENG_FX_GRAIN];

	if (back && e->gr.mark >= 0 && t && t->used && t->run && e->gr.mark < tl_end(t)) {
		if (t->lp) {
			t->la += e->gr.mark - t->S;
			t->lz += e->gr.mark - t->S;
		}
		t->S = e->gr.mark;
		t->sfrac = 0;
		reprime_aligned(e, e->lead);
		e->flash_fire = e->blk + ENG_MS(40);
	}
	unqueue(e, A_GBACK, -1);
	(void)gm_fx(e, ENG_FX_COLOR, false, &e->gr.con, &e->gr.cref);
	(void)gm_fx(e, ENG_FX_VERB, false, &e->gr.von, &e->gr.vref);
	x->on = e->gr.in && x->tgt == ENG_TGT_MASTER ? false : x->on;
	e->gr.ref |= e->gr.p[ENG_GP_MIX] >= GR_BOTTOM ? 1u << ENG_GR_MACRO : 0;
	e->gr.in = e->gr.frz = e->grain.frozen = false;
	e->gr.bon = false;
	e->gr.act = e->gr.lat = 0;
	e->gr.mark = -1;
}

/* Function + Track 4 in the mode, a toggle (playing). Hold the song (cfg.ghold 0): the master
 * loop, latched, from the next bar line (4, 2 or 1 bars: cfg.gbars); again: it lets go at its
 * end (gr_step; once more takes that back). One loop at a time: over the player's own loop, or
 * with no tempo, a nack; Play releases it as any latched loop. Leave the song: the freeze. On:
 * the window holds, the stems stop, and the lead's song frame at the last bar line is the
 * marker. Off: on the next bar line the song resumes from the marker and the grains go (the
 * freeze holds until then; without a tempo, or pressed again before the line: at once).
 */
static void gr_key(struct eng *e)
{
	const struct eng_tl *t = e->lead >= 0 ? &e->tl[e->lead] : NULL;

	bool song = !e->cfg.ghold || bk_n(e); /* (a baked wash's Track 2: always the loop) */

	if (song && e->gr.lp) {
		e->gr.rel = !e->gr.rel;
		return;
	}
	if (song) {
		int ex = loop_emax(e) - e->cfg.gbars;

		if (!e->playing || !e->beat_q || e->loop_on || pending_on(e, A_LOOP, -1) || e->npend == ENG_PEND) {
			nack(e, ENG_NK_STATE);
			return;
		}
		int64_t at = next_point(e, e->M, true);

		e->pad.e0 = e->loop_e;
		e->loop_e = (int8_t)(ex > 0 ? ex : 0);
		e->loop_latch = true;
		pend_add(e, A_LOOP, 0, at, at);
		e->gr.lp = true;
		e->gr.rel = false;
		return;
	}
	if (e->gr.frz && !pending_on(e, A_GBACK, -1) && e->beat_q && e->npend < ENG_PEND) {
		int64_t at = next_point(e, e->M, true);

		pend_add(e, A_GBACK, 0, at, at);
	} else if (e->gr.frz) {
		gr_out(e, true);
	} else if (!e->playing) {
		nack(e, ENG_NK_STATE);
	} else {
		e->gr.frz = true;
		gr_apply(e);
		if (e->gr.frz && t && t->used && t->run) {
			int64_t f = t->S - tl_frames(t, e->M - bar_at(e, e->M));

			e->gr.mark = (int32_t)(f > 0 ? f : 0);
		}
	}
}

/* Fader n under Function in the mode: its control, once it has moved the pickup from where
 * the layer found it. On a song with a baked wash the layer's faders are taken by bk_pull.
 */
static void gr_fader(struct eng *e, int n, uint16_t val, int thaw)
{
	struct eng_slot *s = &e->slot[n];
	int pickup = e->cfg.mac_pickup > DEADBAND ? e->cfg.mac_pickup : DEADBAND;
	int d = (int)val - (int)s->mref;

	if (thaw != TH_MOVE) {
		s->mref = val;
		return;
	}
	if (n == 1 && ((int)val - e->bk.fref >= FAD_NOISE || e->bk.fref - (int)val >= FAD_NOISE)) {
		e->bk.fref = val; /* the wash's fader moved (more than its noise): the ring's ladder waits (lad_tick) */
		e->bk.fat = e->blk;
	}
	if (s->mwait && (bk_n(e) || (d < pickup && d > -pickup))) {
		return;
	}
	s->mwait = false;
	gl_put(e, GL_MAC + n, val); /* a gesture loop takes the ride as it takes a flavor macro's */
	if (bk_n(e)) {
		return; /* its amount follows the fader (bk_pull) */
	}
	e->gr.v[n] = (uint8_t)(val >> 2);
	gr_apply(e);
}

/* ---- the baked wash (engine.h struct eng bk) ---- */
#define BK_GLIDE ENG_MS(60)   /* the fader rests this long on a level before it is opened */

/* The wash's fader is on its way (it moved more than its noise less than BK_GLIDE ago): a ride.
 * A move asked in a ride never takes the ring out for its crossfade: without other room it goes
 * in place on the eighth note. Only a move the fader has rested on may.
 */
static bool bk_ride(const struct eng *e)
{
	return e->blk - e->bk.fat < BK_GLIDE;
}


#define BK_XF    ENG_MS(250)  /* a move, shared out among the washed stems */
#define BK_XMIN  ENG_MS(12)   /* a stem's crossfade at least */
#define BK_QUIT  ENG_MS(2000) /* a move refused on its way for this long is given up */
#define BK_MOM   ENG_MS(300)  /* a scene key held this long swaps back when let go */
#define BK_FLOOR 8            /* of 255: a second scene's fader below this is nothing */
#define BK_ARM   ENG_MS(2000) /* Track 2 held this long arms the lift */

/* The devices' default settings (the studio's): ring (pitch, decay, tone, wet, waves, noise,
 * rate), color (drive, wow, crush, tone), space (decay, tone, smear, time, wet), the color's
 * noise.
 */
static const uint8_t wsc_def[17] = {128, 150, 128, 180, 80, 0, 128, 120, 60, 0, 200, 150, 128, 128, 128, 160, 0};

/* A device's amount under its fader at f (of 255). Its two scenes are the two halves of the one
 * range: the first from nothing to the middle over the whole travel, the second nothing at the
 * fader's bottom and from just above the middle to the top. Fader 2 is the wash's: as it is, and
 * so is every fader when the set's scenes are two sounds (cfg.wsc_two).
 */
static uint8_t bk_amt(const struct eng *e, int n, int f)
{
	if (n == 1 || e->cfg.wsc_two) {
		return (uint8_t)f;
	}
	if (!(e->bk.sc >> n & 1u)) {
		return (uint8_t)(f / 2);
	}
	return (uint8_t)(f < BK_FLOOR ? 0 : 128 + (f - BK_FLOOR) * 127 / (255 - BK_FLOOR));
}

/* Device n to its first or its second scene: its amount goes to the one the same fader place has
 * in that half, as a taken fader's does (FAD_GLIDE a block: no step, and the sound stays the
 * one it is, so nothing is cut). Two sounds: the amount stays and the settings change, so the
 * device's wet dips for this block (the color's and the space's fade in again as a latch does,
 * the ring's is 0) and its tail is cut after it (bk_step).
 */
static void bk_scene(struct eng *e, int n, bool second)
{
	int a = e->bk.gt[n], f = e->bk.sc >> n & 1u ? (a < 128 ? 0 : BK_FLOOR + (a - 128) * (255 - BK_FLOOR) / 127) : a * 2;

	if ((e->bk.sc >> n & 1u) == second) {
		return;
	}
	e->bk.sc ^= (uint8_t)(1u << n);
	if (e->cfg.wsc_two) {
		e->bk.swc |= (uint8_t)(1u << n);
		if (n == 0 && e->gr.von) {
			e->fx[ENG_FX_VERB].egn = 0;
		} else if (n == 2 && e->gr.con) {
			e->fx[ENG_FX_COLOR].egn = 0;
		}
		bk_apply(e);
		return;
	}
	e->bk.gt[n] = bk_amt(e, n, f > 255 ? 255 : f);
	e->bk.glide |= (uint8_t)(1u << n);
}

static void bk_reset(struct eng *e)
{
	memset(&e->bk, 0, sizeof(e->bk));
	e->bk.tl = e->bk.to = -1;
}

/* The freeze ends. Playing: its voices loop on until the move that follows has put one on the
 * song in each one's place (bk_step, a stem at a time); stopped: they are on the song at once.
 */
static void bk_unfreeze(struct eng *e)
{
	if (e->bk.frz && e->playing && !e->bk.st) {
		e->bk.len = ENG_MS(100);
	}
	e->bk.frz = false;
	for (int n = 0; !e->playing && n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		if (v->tl >= 0 && v->bk & BK_FROZEN) {
			frz_off(e, v);
			v->det = false;
			v->dir = 1;
			v->under = true;
			v->uf = 0.0f;
			if (!reprime(e, v, e->tl[v->tl].S, tl_frac(&e->tl[v->tl]))) {
				v->fill = true;
			}
		}
	}
}

/* The wash lets go of everything it holds: the devices off, the stems to be dry (bk_step takes
 * each one there).
 */
static void bk_drop(struct eng *e)
{
	bk_unfreeze(e);
	(void)gm_fx(e, ENG_FX_COLOR, false, &e->gr.con, &e->gr.cref);
	(void)gm_fx(e, ENG_FX_VERB, false, &e->gr.von, &e->gr.vref);
	e->gr.bon = false;
	bk_reset(e);
}

/* The level under the wash fader: its bottom the dry group, then the nearest of the n bakes. A
 * level holds until the fader is past its edge by a tenth of a step, and by no less than the
 * fader's noise and a quarter (25 of 1023: with 5 levels or more a tenth is under the noise, and
 * a fader at rest on an edge would ask for a level on every flicker).
 */
static int bk_level(const struct eng *e, int n)
{
	int v = e->bk.v[1], d = v * n * 10 - e->bk.want * 2550; /* (from the level's place, 2550 a step) */
	int noise = (FAD_NOISE + FAD_NOISE / 4) * 10 * n / 4; /* (of 1023, in these units) */
	int hold = 1275 + (noise > 255 ? noise : 255);

	if (v < 8) {
		return 0;
	}
	return d > -hold && d < hold ? e->bk.want : (2 * v * n + 255) / 510;
}

/* The layer's amounts to the sound: the devices (bk_amt: the fader by its scene), the level. */
static void bk_apply(struct eng *e)
{
	const uint8_t *q[2] = {e->cfg.wsc_on ? e->cfg.wsc[0] : wsc_def, e->cfg.wsc_on ? e->cfg.wsc[e->cfg.wsc_two] : wsc_def};
	const uint8_t *ri = q[e->bk.sc >> 3 & 1u], *co = q[e->bk.sc >> 2 & 1u] + 7, *sp = q[e->bk.sc & 1u] + 11;
	uint8_t *p = e->gr.p, *b = p + ENG_GP_BANK, *c = p + ENG_GP_COLOR, *w = p + ENG_GP_VERB;
	int a = e->bk.v[3];

	b[ENG_BK_PITCH] = ri[0];
	b[ENG_BK_DECAY] = ri[1];
	b[ENG_BK_TONE] = ri[2];
	b[ENG_BK_WET] = (uint8_t)((a * ri[3] + 127) / 255);
	b[ENG_BK_WAVES] = ri[4];
	b[ENG_BK_WRATE] = 64;
	b[ENG_BK_NOISE] = ri[5];
	b[ENG_BK_NRATE] = ri[6];
	a = e->bk.v[2];
	for (int i = 0; i < 3; i++) {
		c[i] = (uint8_t)((a * co[i] + 127) / 255);
	}
	c[3] = (uint8_t)(255 - (a * (255 - co[3]) + 127) / 255);
	e->bk.cn = (uint8_t)((a * co[9] + 127) / 255);
	a = e->bk.v[0];
	w[0] = (uint8_t)((a * sp[4] + 127) / 255);
	memcpy(w + 1, sp, 4);
	gr_devs(e);
	int n = bk_n(e), lv = bk_level(e, n);

	e->bk.ref = e->bk.ref && lv;
	if (e->bk.pick && lv != e->bk.want) {
		return; /* an entry holds the level until the fader reaches it */
	}
	e->bk.pick = false;
	if (!e->bk.ref && lv != e->bk.want) {
		e->bk.want = (uint8_t)lv;
		e->bk.at = e->blk;
	}
}

/* A scene key: the device's other scene (bk_scene). */
static void bk_swap(struct eng *e, int k)
{
	bk_scene(e, k, !(e->bk.sc >> k & 1u));
	e->flash_fire = e->blk + ENG_MS(40);
}

/* The lift: every device at its bottom and in its first scene, the wash back to the dry group,
 * the held loop let go. The faders take their controls again at a move (the pickup). fast: the
 * brake's (the dry group is what brakes).
 */
static void bk_lift(struct eng *e, bool fast)
{
	bk_unfreeze(e);
	memset(e->bk.v, 0, sizeof(e->bk.v));
	memset(e->bk.gt, 0, sizeof(e->bk.gt));
	e->bk.swc |= e->cfg.wsc_two ? e->bk.sc : 0;
	e->bk.sc = e->bk.lift = 0;
	e->bk.pick = e->bk.ref = e->bk.t2 = false;
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->slot[n].mwait = true;
		e->slot[n].mref = e->fpos[n];
	}
	e->bk.want = 1; /* (bk_apply: a change) */
	bk_apply(e);
	e->bk.at = e->blk - BK_GLIDE;
	e->bk.len = fast ? ENG_MS(30) : 0;
	if (e->gr.lp) {
		unqueue(e, A_LOOP, -1);
		loop_off(e);
		e->loop_e = e->pad.e0;
		e->gr.lp = e->gr.rel = false;
	}
	e->flash_fire = e->blk + ENG_MS(40);
}

/* A Track key in the layer. 1, 3, 4: the scene of the device on that fader, swapped at the
 * press; let go after BK_MOM: back (a tap stays). 2: a tap the bar-loop hold (gr_key), held
 * BK_ARM: the lift is armed (bk_tick).
 */
static void bk_key(struct eng *e, int k, bool dn)
{
	uint8_t bit = (uint8_t)(1u << k);

	if (k == ENG_T2) {
		if (!dn && e->bk.t2) {
			gr_key(e);
		}
		e->bk.t2 = dn;
	} else if (dn) {
		e->bk.mom |= bit;
		bk_swap(e, k);
	} else if (e->bk.mom & bit) {
		e->bk.mom &= (uint8_t)~bit;
		if (e->blk - e->kdown[k] >= BK_MOM) {
			bk_swap(e, k);
		}
	}
}

/* Function up (the layer not latched: its keys end with it), or a tap of it with the layer
 * latched: an armed lift fires.
 */
static void bk_fn_up(struct eng *e)
{
	if (!bk_n(e)) {
		return;
	}
	for (int k = 0; !e->gr.layer && k < ENG_SLOTS; k++) {
		if (e->bk.mom >> k & 1u) {
			bk_key(e, k, false);
		}
	}
	e->bk.t2 = e->gr.layer && e->bk.t2;
	if (e->bk.lift) {
		bk_lift(e, false);
	}
}

/* A freeze's way back takes a second voice, a stem at a time. Its reads and a voice are asked
 * before the freeze (nothing that asks for more is admitted while it is held, bk_busy): the
 * dearest stem's, else the freeze is refused.
 */
static bool bk_back(struct eng *e)
{
	uint64_t rate = 0;

	for (int i = 0; i < ENG_SLOTS; i++) {
		const struct eng_slot *s = &e->slot[i];
		const struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;
		uint64_t r = v && v->bk ? vrate(e->tl[v->tl].inc_q, s->half) >> v->sh : 0;

		rate = r > rate ? r : rate;
	}
	if (voice_spare(e) >= 0 && admit(e, -1, false, rate)) {
		return true;
	}
	nack(e, voice_spare(e) < 0 ? ENG_NK_VOICE : ENG_NK_READ);
	return false;
}

/* Function + fwd held past a tap. The wash off: it comes in over the set's ramp (a beat), at the
 * fader's level, or with the fader at its bottom at the set's entry level (the deepest), which
 * the fader takes over when it reaches it. The wash on: the freeze, while held: each washed
 * stem's bake loops where it is (its next quarter second, there and back: no seam and no second
 * voice), the other stems play on.
 */
static void bk_fwd(struct eng *e)
{
	int n = bk_n(e), got = 0;

	if (!e->bk.cur && e->bk.to <= 0) {
		int lv = bk_level(e, n), q = e->cfg.w_ramp ? e->cfg.w_ramp : 4;
		uint64_t len = (beat_or_nominal(e) >> 32) * (uint64_t)q / (4u * ENG_BLOCK);

		if (!lv) {
			lv = e->cfg.w_entry && e->cfg.w_entry <= n ? e->cfg.w_entry : n;
			e->bk.pick = true;
		}
		e->bk.ref = false;
		e->bk.want = (uint8_t)lv;
		e->bk.at = e->blk - BK_GLIDE;
		e->bk.len = (uint16_t)(len < 5 ? 5 : len > 4000 ? 4000 : len);
		return;
	}
	if (!bk_back(e)) {
		return;
	}
	for (int i = 0; !e->bk.st && !e->bk.frz && e->playing && e->tape == TAPE_OFF && e->brp.v < 0 && i < ENG_SLOTS; i++) {
		const struct eng_slot *s = &e->slot[i];
		struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

		if (!v || !v->bk || s->vb >= 0 || v->under || v->hold || !aligned(e, s->va) ||
		    v->ipos + (int64_t)BK_FZ * (ENG_FPB << v->sh) > (int64_t)v->frames) {
			continue; /* (a reversed or half-speed slot, a song's last quarter second: plays on) */
		}
		v->bk |= BK_FROZEN;
		v->det = true;
		e->bk.fz[i] = (int32_t)v->ipos;
		got++;
	}
	if (!got) {
		nack(e, ENG_NK_EMPTY);
		return;
	}
	e->bk.frz = true;
	e->flash_fire = e->blk + ENG_MS(40);
}

/* Per block: the layer's faders on a song with a baked wash. The layer finds them where they
 * stood as volumes, mostly at the top, and takes one only by a deliberate move: FAD_NOISE away
 * from where it was found for FAD_HOLD blocks (a scan's spike is no move; a drift is followed,
 * a count each FAD_LEAK). Turned up, or pulled to the bottom: taken then. Pulled down: not on
 * its way (the device would come up near full for the length of the pull) but where it has
 * rested: FAD_STOP after a pull at a hand's speed, FAD_REST after a creep. Taken, a device's amount goes to its fader FAD_GLIDE a block from where it
 * is, the fader moving on or not; there, it follows the fader FAD_FOLLOW a block at most (a
 * hand is not faster): never a step. The wash's level goes there by its move. Back home a
 * volume waits for the same deliberate move (vol_catch).
 */
#define FAD_HOLD   ENG_MS(14) /* a move stays this long: a contact's spike (12 ms) is none */
#define FAD_FAST   ENG_MS(60)  /* two steps of a pull this close: a hand's pull ... */
#define FAD_HAND   ENG_MS(300) /* ... for this long (it slows into its stop), and its end a clear stop */
#define FAD_STOP   ENG_MS(110) /* ... taken after this rest */
#define FAD_REST   ENG_MS(250) /* a creep (it may be going on): after this */
#define FAD_LEAK   ENG_MS(100)
#define FAD_GLIDE  2 /* of 255 */
#define FAD_FOLLOW 8

static void bk_take(struct eng *e, int n)
{
	e->slot[n].mwait = false;
	e->bk.pull[n] = 0;
	e->bk.glide |= (uint8_t)(1u << n);
	gl_put(e, GL_MAC + n, e->fpos[n]);
}

static void bk_pull(struct eng *e)
{
	bool lay = e->ctx == C_FN || gr_lay(e);

	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		uint16_t *ref = lay ? &s->mref : &s->fref; /* (home: the volume waits the same way) */
		int x = e->fpos[n], d = x - (int)*ref;

		e->bk.hand[n] = (uint8_t)(e->bk.hand[n] - (e->bk.hand[n] && e->blk % 2u == 0));
		if (!lay && s->mwait && e->bk.pull[n]) { /* Function let go inside a pull's rest: taken now */
			bk_take(e, n);
			e->bk.gt[n] = bk_amt(e, n, e->fpos[n] >> 2);
		}
		if (!(lay ? s->mwait : s->wait && e->ctx == C_HOME) || e->fpos[n] == 0xFFFFu) {
			e->bk.pull[n] = 0;
			e->bk.moved[n] = 0;
		} else if (d > -FAD_NOISE && d < FAD_NOISE) {
			e->bk.moved[n] = 0;
			*ref = (uint16_t)(*ref + (e->blk % FAD_LEAK ? 0 : (d > 0) - (d < 0)));
			if (e->bk.pull[n] && e->blk - e->bk.pull[n] >= (e->bk.hand[n] ? FAD_STOP : FAD_REST)) {
				bk_take(e, n);
			}
		} else if (++e->bk.moved[n] >= FAD_HOLD) {
			uint16_t from = *ref;

			*ref = (uint16_t)x;
			e->bk.moved[n] = 0;
			if (!lay) {
				vol_catch(e, n, from);
			} else if (d > 0 || x <= FAD_NOISE) {
				bk_take(e, n);
			} else {
				if (e->bk.pull[n] && e->blk - e->bk.pull[n] < FAD_FAST) {
					e->bk.hand[n] = FAD_HAND / 2;
				}
				e->bk.pull[n] = e->blk ? e->blk : 1;
			}
		}
		if (lay && !s->mwait && bk_n(e) && e->fpos[n] != 0xFFFFu) {
			e->bk.gt[n] = bk_amt(e, n, e->fpos[n] >> 2); /* the layer has the fader: where its amount goes */
		}
		if (bk_n(e) && e->bk.v[n] != e->bk.gt[n]) {
			int to = e->bk.gt[n], v = e->bk.v[n], by = n == 1 ? 255 : e->bk.glide >> n & 1u ? FAD_GLIDE : FAD_FOLLOW;

			v += to - v > by ? by : to - v < -by ? -by : to - v;
			e->bk.v[n] = (uint8_t)v;
			gr_apply(e);
		} else {
			e->bk.glide &= (uint8_t)~(1u << n);
		}
	}
}

/* Per block (tick): Track 2 held arms the lift, which fires 2 bars on by itself; Function + fwd held. */
static void bk_tick(struct eng *e)
{
	int n = bk_n(e);

	if (!n) {
		e->bk.fwd = e->bk.lift = 0;
		e->bk.t2 = false;
		return;
	}
	bk_pull(e);
	if (e->bk.t2 && e->blk - e->kdown[ENG_T2] >= BK_ARM) {
		e->bk.t2 = false;
		e->bk.lift = 1;
		e->bk.lift_at = (uint32_t)(e->M + (int64_t)((beat_or_nominal(e) >> 32) * 2u * e->bpb));
		e->flash_fire = e->blk + ENG_MS(40);
	}
	if (e->bk.lift && e->playing && (int32_t)((uint32_t)e->M - e->bk.lift_at) >= 0) {
		bk_lift(e, false);
	}
	/* (a freeze with its key gone too: rwd pressed in the block fwd came up takes bk.fwd before this) */
	if ((e->bk.fwd || e->bk.frz) && (e->ctx != C_FN || !down(e, ENG_FWD))) {
		bk_unfreeze(e); /* the bakes from where the song is now: the loops fade into them */
		e->bk.fwd = 0;
	} else if (e->bk.fwd == 1 && e->blk - e->kdown[ENG_FWD] >= SPD_TAP_BLOCKS - 1) {
		e->bk.fwd = 2;
		bk_fwd(e);
	}
}

/* The slot whose stem is to go to another level next (its voice reads another than its stem is to
 * have, or loops in a freeze that is over), in the lead's roll order; -1: none (a slot in a
 * switch of its own waits for it).
 */
static int bk_next(const struct eng *e)
{
	unsigned mis = 0;

	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		const struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

		if (v && v->tl >= 0 && !v->hold && s->vb < 0 &&
		    v->bk != bk_tgt(e, v->tl, v->stem)) { /* (in a freeze's loop: never equal) */
			mis |= 1u << n;
		}
	}
	if (!mis) {
		return -1;
	}
	uint8_t roll = e->lead >= 0 ? e->tl[e->lead].song.roll : 0xE4u;

	for (int p = 0; p < ENG_SLOTS; p++) {
		for (int n = 0; n < ENG_SLOTS; n++) {
			const struct eng_voice *v = &e->voice[e->slot[n].va];

			if (mis >> n & 1u && e->tl[v->tl].song.stem[v->stem].role == (roll >> 2 * p & 3u)) {
				return n;
			}
		}
	}
	return __builtin_ctz(mis);
}

/* Stopped, nothing sounds: every voice goes to level lv's track of its stem where it stands, with
 * no second voice and no crossfade.
 */
static void bk_put(struct eng *e, int lv)
{
	e->bk.lvl = (uint8_t)lv;
	e->bk.cur = (int8_t)lv;
	for (int i = 0; i < ENG_VOICES; i++) {
		struct eng_voice *v = &e->voice[i];

		if (v->tl >= 0 && v->bk != bk_tgt(e, v->tl, v->stem)) {
			voice_track(e, v, 0); /* (its ring fills, and it picks up where it stands: recover) */
		}
	}
}

/* The level wanted while stopped is the one Play starts on. The bakes may read more than their
 * stems (a lo-fi stem's in a song with a 48 kHz one): asked as a start is, and refused the level
 * stays as it was.
 */
static void bk_place(struct eng *e)
{
	int was = e->bk.cur;

	bk_put(e, e->bk.want);
	e->bk.len = 0;
	bool rd = admit(e, -1, false, 0);

	if (!rd || !cpu_ok(e)) {
		bk_put(e, was);
		e->bk.want = (uint8_t)was;
		e->bk.ref = true;
		e->refusals++;
		nack(e, rd ? ENG_NK_CPU : ENG_NK_READ);
	}
}

/* A level move on its way: a stem between two levels, one whose turn or whose way back is still
 * to come, a freeze. What would raise the read rate or take a voice is refused until it is over
 * (bk_busy: the song speed up, a slot back from half speed, a mix-in, a swap, a roll or take, the
 * master record's reserve), so the move's next stem finds the room its first one had. Not while
 * the move stands still on a refusal (bk.rf: no stem crossfading, the next one waiting to be
 * tried again): then what is asked may be what makes its room (the song speed back to x 1).
 */
static bool bk_move(const struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->slot[n].vb >= 0 && e->slot[n].xown == X_BAKE) {
			return true;
		}
	}
	return e->bk.st || e->bk.frz || bk_next(e) >= 0;
}

static bool bk_busy(struct eng *e)
{
	bool xf = false;

	for (int n = 0; n < ENG_SLOTS; n++) {
		xf = xf || (e->slot[n].vb >= 0 && e->slot[n].xown == X_BAKE);
	}
	if (!bk_move(e) || (e->bk.rf && !xf && !e->bk.frz)) {
		return false;
	}
	e->nk.over = 0; /* (busy as said: not the cap's, whatever number an earlier latch left) */
	nack(e, ENG_NK_BUSY);
	return true;
}

/* A level is refused only where the stems on it would not fit: with no room for a stem's
 * crossfade (after the ring's whole ladder) the washed stems go there in place: cut as a Track key
 * cuts (a block's ramp), their voices put on the level's tracks where they stand (no second
 * voice: a cut voice costs CUT), and back when the track's ring is full. So what a move is asked
 * for is its end, whatever came up first. bk_fits: the end's reads and cycles (a bake may read
 * more than its stem); 0, or the refusal's rule. The way down to the dry stems is not asked.
 */
static int bk_fits(struct eng *e)
{
	uint8_t was[ENG_VOICES][2];

	for (int i = 0; i < ENG_VOICES; i++) {
		struct eng_voice *v = &e->voice[i];
		int to = v->tl >= 0 ? bk_tgt(e, v->tl, v->stem) : 0;

		was[i][0] = v->sh;
		was[i][1] = v->bk;
		if (v->tl >= 0 && v->stem < ENG_SLOTS && v->bk != to) {
			v->sh = to ? bk_sh(&e->tl[v->tl].song) : e->tl[v->tl].song.stem[v->stem].sh;
			v->bk = (uint8_t)to; /* (the ring a first stem on a bake starts is in the count) */
		}
	}
	/* (the wash is not refused for the ring: the ring goes out for the level, lad_tick brings it back) */
	int why = !admit(e, -1, false, 0) ? ENG_NK_READ : !lad_fit(e, LAD_N - 1) ? ENG_NK_CPU : 0;

	for (int i = 0; i < ENG_VOICES; i++) {
		e->voice[i].sh = was[i][0];
		e->voice[i].bk = was[i][1];
	}
	return why;
}

static void bk_dip(struct eng *e)
{
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		const struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

		if (v && v->tl >= 0 && !v->hold && s->vb < 0 && v->bk != bk_tgt(e, v->tl, v->stem)) {
			e->bk.dip |= (uint8_t)(1u << n);
			ramp_to(&s->mute, 0.0f, ENG_BLOCK);
		}
	}
}

/* Slot n of a dip, a block on: silent, its voice to the track; the track there, the cut ends. */
static void bk_dip_step(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

	if (v && v->tl >= 0 && v->bk != bk_tgt(e, v->tl, v->stem)) {
		if (s->mute.v <= 0.0f) {
			voice_track(e, v, 0);
		}
		return;
	}
	if (v && v->tl >= 0 && v->under) {
		return;
	}
	e->bk.dip &= (uint8_t)~(1u << n);
	if (!s->cut && !s->setup && !e->gr.hold && !(e->spd_dip >> n & 1u)) {
		ramp_to(&s->mute, 1.0f, ENG_BLOCK);
	}
}

/* This block has an eighth note of the master's grid in it (no tempo known: of the nominal one).
 * Where the stems go in place (a cut) they go there, at the level the fader has then: a ride
 * with no room cuts in time, two a beat at most.
 */
static bool bk_eighth(const struct eng *e)
{
	int64_t st = (int64_t)(beat_or_nominal(e) / 2), m = (int64_t)((uint64_t)e->M << 32) - e->g0_q;

	return floordiv(m, st) != floordiv(m + ((int64_t)ENG_BLOCK << 32), st);
}

/* The move to the level the fader is on would go in place: its first stem's crossfade has no
 * voice, no reads or no CPU (the ring out of the count: it makes way for one). Asked on an
 * eighth note with the fader on no level for a crossfade's rest, so a fast ride cuts in time too.
 */
static bool bk_tight(struct eng *e)
{
	uint8_t was = e->bk.lvl;

	e->bk.lvl = e->bk.want;
	int m = bk_next(e);
	bool ok = true;

	if (m >= 0) {
		struct eng_slot *s = &e->slot[m];
		const struct eng_voice *v = &e->voice[s->va];
		int j = v->tl, k = v->stem;

		ok = admit(e, -1, false, vrate(e->tl[j].inc_q, s->half) >> e->tl[j].song.stem[k].sh);
		s->vb = (int8_t)(ok ? voice_alloc(e, m, j, k) : -1);
		ok = s->vb >= 0 && cy_over(e) <= (bank_runs(e) && !bk_ride(e) ? bank_cy(e) : 0);
		voice_free(e, s->vb);
		s->vb = -1;
	}
	e->bk.lvl = was;
	return !ok;
}

/* Per block, before the mix: the lead's bakes or none; the freeze's loops turn; a move that is
 * due begins; a stem whose new track's ring is full crossfades to it, and the next stem's is
 * opened when that is over.
 */
static void bk_step(struct eng *e)
{
	int kn = 0, busy = -1;

	for (int i = 0; i < ENG_VOICES; i++) {
		const struct eng_voice *v = &e->voice[i];

		if (v->tl >= 0 && v->bk && e->tl[v->tl].song.nbake > kn) {
			kn = e->tl[v->tl].song.nbake;
		}
	}
	e->bk.kn = (uint8_t)kn;
	int n = bk_n(e);

	if (!n) {
		if (e->bk.tl >= 0) {
			bk_drop(e);
		}
		if (!kn) {
			return;
		}
	} else {
		e->bk.tl = (int8_t)(e->lead >= 0 ? e->lead : 0);
	}
	if (e->bk.swc) { /* a scene's sound swapped a block ago: the old one's tail is cut */
		if (e->bk.swc & 1u) {
			memset(e->verb.line, fx_mu_enc(0.0f), sizeof(e->verb.line));
			e->verb.lp = e->verb.yl = e->verb.yr = 0.0f;
		}
		if (e->bk.swc & 8u) {
			memset(e->bank.y, 0, sizeof(e->bank.y));
		}
		e->bk.swc = 0;
	}
	if (e->bk.frz && !e->playing) {
		bk_unfreeze(e);
	}
	for (int i = 0; i < ENG_SLOTS; i++) {
		struct eng_slot *s = &e->slot[i];
		struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

		if (v && v->tl >= 0 && v->bk & BK_FROZEN) {
			int64_t z = e->bk.fz[i] + (int64_t)BK_FZ * (ENG_FPB << v->sh);

			if (!v->det) { /* (a tape start put it back on the song) */
				v->bk &= (uint8_t)~BK_FROZEN;
			} else if (v->dir > 0 ? v->ipos >= z : v->ipos <= e->bk.fz[i]) {
				turn(e, v, (int8_t)-v->dir);
			}
		}
		if (e->bk.dip >> i & 1u) {
			busy = i;
			bk_dip_step(e, i);
		}
		if (s->vb >= 0 && s->xown == X_BAKE) {
			busy = i;
			if (!s->x.left && s->x.v <= 0.0f && e->playing && !e->voice[s->vb].under) {
				ramp_to(&s->x, 1.0f, s->xlen);
			}
		}
	}
	/* a level refused for room is asked again (not shown) where the fader still has it; one the
	 * CPU guard took (the model said it fit), when the guard's hold is over
	 */
	if (n && e->bk.rty && !e->bk.st && (int32_t)(e->blk - e->bk.retry) >= 0 && (int32_t)(e->blk - e->gr.lad_hold) >= 0) {
		int lv = bk_level(e, n);

		e->bk.at = lv != e->bk.want ? e->blk : e->bk.at; /* (the fader's rest counts from its arrival) */
		e->bk.want = (uint8_t)lv;
		e->bk.rty = lv != e->bk.cur;
	}
	/* a fader on its way for a crossfade's length with no rest on a level (a fast ride, not a hand's one
	 * throw to a level): in place on the eighth note, room or not
	 */
	bool rest = e->blk - e->bk.at >= BK_GLIDE;

	if (rest) {
		e->bk.rest = e->blk;
	}
	bool ride = e->blk - e->bk.rest >= BK_XF && bk_eighth(e);

	/* (a tempo on its way up, a speed step before its beat: the move begins at the speed it will have) */
	if (n && !e->bk.st && !e->bk.frz && e->bk.want != e->bk.cur && e->playing && !(e->bpm_steps && e->bpm_tgt > e->bpm) &&
	    (ride || (bk_eighth(e) && (e->bk.tight || bk_tight(e))) || (rest && (int32_t)(e->blk - e->bk.retry) >= 0))) {
		e->bk.lvl = e->bk.want;
		e->bk.to = (int8_t)e->bk.want;
		e->bk.st = 1;
		e->bk.tight = e->bk.tight || ride;
	} else {
		ride = false;
	}
	if (n && !e->playing && !e->bk.st && e->bk.want != e->bk.cur && e->blk - e->bk.at >= BK_GLIDE) {
		bk_place(e);
	}
	if (busy >= 0 || !e->playing || e->bk.frz || e->tape != TAPE_OFF) {
		return;
	}
	int m = bk_next(e);

	if (m < 0) { /* every stem is where it is to be */
		if (e->bk.st) {
			e->bk.cur = (int8_t)e->bk.lvl;
			e->bk.to = -1;
			e->bk.st = 0;
		}
		e->bk.rf = 0;
		e->bk.len = e->bk.want == e->bk.cur ? 0 : e->bk.len;
		return;
	}
	if ((int32_t)(e->blk - e->bk.retry) < 0 && !(e->bk.tight && bk_eighth(e))) {
		return;
	}
	const struct eng_voice *v = &e->voice[e->slot[m].va];
	int w = __builtin_popcount(e->tl[v->tl].song.bgrp), len = (e->bk.len ? e->bk.len : BK_XF) / (w ? w : 1);
	bool own = !(v->bk & BK_FROZEN) && !aligned(e, e->slot[m].va) && !v->rj; /* reversed, at half speed: where it is (un-reversed and not back yet: on the song) */
	int64_t ip = v->ipos;
	uint32_t fr = v->frac;
	int8_t dir = v->dir;

	e->bk.shh = true; /* (shown below, if the stems cannot go in place either) */
	bool ok = !ride && sched_switch(e, m, v->tl, v->stem, e->M,
				       ((uint32_t)len < BK_XMIN ? BK_XMIN : (uint32_t)len) * ENG_BLOCK, X_BAKE, false);

	e->bk.shh = false;
	if (ok) {
		struct eng_voice *nv = &e->voice[e->slot[m].vb];

		if (own) {
			nv->ipos = ip;
			nv->frac = fr;
			nv->dir = dir;
		}
		e->bk.st = e->bk.st == 1 ? 2 : e->bk.st;
		e->bk.rf = 0; /* on its way again */
		e->bk.tight = false;
	} else if (e->gr.lad_wait) { /* the ring's ladder is making the room: its bands fade out */
		e->gr.lad_wait = false;
		e->bk.retry = e->blk + FX_BANK_FADE + 1;
	} else {
		e->bk.tight = true;
		if (!bk_eighth(e)) { /* in place is a cut: on the next eighth note, at the level the fader has then */
			if (e->bk.st == 1) {
				e->bk.lvl = (uint8_t)e->bk.cur;
				e->bk.to = -1;
				e->bk.st = 0;
			}
			return;
		}
		int why = e->bk.lvl ? bk_fits(e) : 0;

		if (why && e->gr.lad_wait) { /* the level's room is a band fade away */
			e->gr.lad_wait = false;
			e->bk.retry = e->blk + FX_BANK_FADE + 1;
			return;
		}
		if (!why) {
			bk_dip(e);
			e->bk.st = 2;
			e->bk.rf = 0;
			return;
		}
		if (e->bk.st == 1) { /* refused before a stem went: the level stays, and is asked again */
			e->bk.lvl = e->bk.want = (uint8_t)e->bk.cur;
			e->bk.to = -1;
			e->bk.st = 0;
			e->bk.len = 0;
		} else if (e->bk.rf && e->bk.lvl != e->bk.cur && e->blk - e->bk.rf >= BK_QUIT) {
			/* no room for the rest in 2 s: the stems that went come back to the others' level */
			e->bk.lvl = e->bk.want = (uint8_t)e->bk.cur;
			e->bk.to = -1;
			e->bk.len = 0;
			e->bk.rf = 0;
		} else if (!e->bk.rf) { /* refused on its way: tried again for 2 s */
			e->bk.rf = e->blk ? e->blk : 1;
		}
		if (!e->bk.rty) { /* shown once, for as long as it is asked again */
			e->refusals++;
			nack(e, why);
		}
		e->bk.rty = true;
		e->bk.retry = e->blk + BK_XF;
	}
}

/* The layer's color or space is on the wash only (the set's choice), not on the whole mix. */
static bool bk_own(const struct eng *e, int id)
{
	return e->cfg.w_grp && e->bk.tl >= 0 && e->fx[id].tgt == ENG_TGT_MASTER &&
	       (id == ENG_FX_COLOR ? e->gr.con : id == ENG_FX_VERB && e->gr.von);
}

/* The wash's bus has something of its own on it (the ring; the layer's color or space, when the
 * set says so). Only then does a washed stem's slot go there: with nothing on it the slot goes
 * into the mix as any other.
 */
static bool bk_bus(const struct eng *e)
{
	return e->gr.bon || e->bank.w1 > 0.0f || bk_own(e, ENG_FX_COLOR) || bk_own(e, ENG_FX_VERB);
}

/* A slot's share on the wash's bus: what of it reads a bake (a crossfade's two voices by its
 * position).
 */
static float bk_w(const struct eng *e, const struct eng_slot *s)
{
	bool xf = s->vb >= 0 && !e->voice[s->vb].hold;
	float a = s->va >= 0 && e->voice[s->va].bk ? 1.0f : 0.0f;

	return xf ? a + ((e->voice[s->vb].bk ? 1.0f : 0.0f) - a) * s->x.v : a;
}

/* The wash into the mix: the ring (the band bank) on it, and only on it, first; then, when the
 * set says so, the layer's color and space on it alone. A washed stem's voice renders into its
 * slot as its stem does (the slot's chain, pan and send on it); the slot's output comes here.
 */
static void gr_bank(struct eng *e, float *l, float *r, int nb);
static void fx_run(struct eng *e, int id, float *l, float *r);

static void bk_mix(struct eng *e, float *L, float *R, bool any)
{
	float *l = e->cy[0], *r = e->cy[1]; /* the wash's bus: the washed stems' slots, after their chains */
	int nb = ENG_BLOCK >> e->hs;
	bool bank = e->gr.bon || e->bank.w1 > 0.0f;
	bool co = bk_own(e, ENG_FX_COLOR), ve = bk_own(e, ENG_FX_VERB);

	/* the ring with nothing on the bus and its tail rung out: at rest until a stem reads a bake */
	e->gr.bidle = bank && e->bk.tl >= 0 && !any && fx_bank_quiet(&e->bank);
	if (e->gr.bidle && !e->gr.bon) {
		e->bank.w1 = 0.0f; /* turned off: gone from the bus */
	}
	if (!any && (e->bk.tl < 0 || !(bank || co || ve))) {
		return; /* (nothing on it: the ring's tail, the devices' tails) */
	}
	if (bank && !e->gr.bidle) {
		for (int i = 0; i < nb; i++) {
			e->bank.in[i] = 0.5f * (l[i] + r[i]);
		}
		ST_IN();
		gr_bank(e, l, r, nb);
		ST_OUT(ENG_ST_BANK);
	}
	if (co) {
		fx_run(e, ENG_FX_COLOR, l, r);
	}
	if (ve) {
		fx_run(e, ENG_FX_VERB, l, r);
	}
	for (int i = 0; i < nb; i++) {
		L[i] += l[i];
		R[i] += r[i];
	}
}

/* Per block. Granular taken from the master (the CPU guard, another set): the mode lets go, and
 * the macro stays out until it has been back at its bottom. The stems the freeze stopped come
 * back once the cap has room for them: what the master chain holds beside the grains lets go
 * first, then the grains.
 */
static void gr_step(struct eng *e)
{
	bk_step(e);
	if (e->gr.wait && e->cfg.pads == ENG_PAD_GRAIN) { /* a request that waits for a fade: again */
		e->gr.wait = false;
		gr_apply(e);
	}
	struct eng_inst *x = &e->fx[ENG_FX_GRAIN];
	static const uint8_t chain[] = {ENG_FX_VERB, ENG_FX_COLOR, ENG_FX_COLOR2, ENG_FX_FM};

	if (e->gr.lp) { /* the held loop: gone by another hand, or let go in its last block (seamless) */
		const struct eng_tl *t = e->lead >= 0 ? &e->tl[e->lead] : NULL;
		bool q = pending_on(e, A_LOOP, -1);
		bool end = t && t->lp && t->S + tl_frames(t, ENG_BLOCK) >= t->lz;

		if ((!q && !e->loop_on) || (e->gr.rel && (q || end || !t || !t->lp))) {
			unqueue(e, A_LOOP, -1);
			loop_off(e);
			e->loop_e = e->pad.e0;
			e->gr.lp = e->gr.rel = false;
		}
	}

	if ((e->gr.in && !(x->tgt == ENG_TGT_MASTER && x->on && e->cfg.pads == ENG_PAD_GRAIN)) ||
	    (e->gr.frz && !e->playing)) { /* (a stop while frozen: the freeze and its marker go) */
		gr_out(e, false);
	}
	if (e->gr.hold && !e->gr.frz && !pending_on(e, A_GBACK, -1)) {
		float was[ENG_SLOTS];
		bool any = false, ok;

		e->gr.hold = false;
		for (int n = 0; n < ENG_SLOTS; n++) { /* the model with the stems back */
			was[n] = e->slot[n].mute.tgt;
			e->slot[n].mute.tgt = e->slot[n].cut || e->slot[n].setup ? was[n] : 1.0f;
		}
		ok = room(e);
		for (int n = 0; n < ENG_SLOTS; n++) {
			e->slot[n].mute.tgt = was[n];
		}
		if (ok) {
			update_mutes(e);
			return;
		}
		e->gr.hold = true;
		for (size_t i = 0; i < sizeof(chain); i++) {
			if (e->fx[chain[i]].tgt == ENG_TGT_MASTER) {
				e->fx[chain[i]].on = false;
				any = true;
			}
		}
		if (!any && x->tgt == ENG_TGT_MASTER) {
			x->on = false;
		}
	}
}

/* Chance: each action's own RNG rolls once per grid step while its effect is engaged (at 0 %
 * too, so the stream never depends on the param); under the chance (page 2 f3 / f4) it fires.
 * Grid: the chain node's that holds the effect, else 1/16 beat.
 */
static void chance(struct eng *e)
{
	static const uint8_t inst[ENG_ACTS] = {ENG_FX_VERB, ENG_FX_VERB, ENG_FX_BREP,
					       ENG_FX_BREP, ENG_FX_GRAIN, ENG_FX_GRAIN};
	uint64_t beat = beat_or_nominal(e);
	int64_t org = e->beat_q ? bar_org(e) : 0;
	int64_t x0 = (int64_t)((uint64_t)e->M << 32) - org, x1 = x0 + ((int64_t)ENG_BLOCK << 32);

	if (!e->playing) {
		return;
	}
	for (int a = ENG_ACT_RETRIG; a < ENG_ACTS; a++) {
		const struct eng_inst *x = &e->fx[inst[a]];
		int g = 1, k = inst_node(e, x->tgt, inst[a]);

		if (x->tgt < 0 || !x->on) {
			continue;
		}
		g = k >= 0 ? e->slot[x->tgt].ngrid[k] : g;
		int64_t st = (int64_t)(g == 5 ? beat * e->bpb : g == 4 ? beat : beat >> (5 - g));
		int64_t cnt = floordiv(x1 - 1, st) - floordiv(x0 - 1, st);
		float c = knob(e, inst[a], 6 + (a & 1));

		for (; cnt > 0; cnt--) {
			uint32_t u = fx_rng(&e->rng[a]);

			if ((float)(u >> 8) * (1.0f / 16777216.0f) < c && eng_fx_fire(e, a, x->tgt)) {
				e->fires++;
			}
		}
	}
}

static int mt_inst(const struct eng *e, int n, const struct eng_mt *m, int *tgt);

/* The CPU guard (and a live take over the budget: cpu_shed without the live slot, until the
 * cycles it frees cover the excess): the newest effect fades out (an outcome event). Nothing
 * latches it again while it fades, and a macro that drives it (its node, its send, its beat repeat) leaves it
 * alone until the macro is back at the bottom: the guard is never undone the next block.
 */
/* A granular set puts the grains first. The stems' effect to take back for them: the dearest
 * one that is on a slot or on the send bus; -1: none is on (*fading: one is still fading out).
 */
static int gr_stem_fx(const struct eng *e, bool *fading)
{
	int best = -1, bc = -1;

	for (int id = 0; id < ENG_FX_N; id++) {
		const struct eng_inst *x = &e->fx[id];

		if (id == ENG_FX_GRAIN || x->tgt < 0 || (x->tgt >= ENG_SLOTS && x->tgt != ENG_TGT_SEND)) {
			continue;
		}
		if (!x->on) {
			*fading = true;
		} else if (fx_cost(e, id, x->k) > bc) {
			best = id;
			bc = fx_cost(e, id, x->k);
		}
	}
	return best;
}

static int cpu_shed(struct eng *e, bool live)
{
	int best = -1, c;

	if (live && lad_down(e, LAD_LOW)) { /* the ring's ladder first: no flash (cpu_guard: its rung held) */
		return 1;
	}

	for (int id = 0; id < ENG_FX_N; id++) {
		if (e->fx[id].tgt >= 0 && e->fx[id].on && (best < 0 || e->fx[id].seq > e->fx[best].seq)) {
			best = id;
		}
	}
	if (e->cfg.pads == ENG_PAD_GRAIN) {
		/* a granular set's order: the stems' effects until the stems are dry, then the band
		 * bank (not one that is out or at rest: it frees nothing), the echo-verb and tape
		 * color the mode put on the master, then the newest of what is left (the grains); the
		 * voices last (shed_voice), as in any set
		 */
		bool fading = false;
		int g = gr_stem_fx(e, &fading);

		if (g >= 0) {
			best = g;
		} else if (bank_runs(e) && lad_tab[e->gr.lad].bands) {
			e->gr.bon = false;
			e->gr.bref = true;
			e->cpu_fades++;
			nack(e, ENG_NK_GUARD); /* what is taken goes with the double flash, as a refusal does */
			return ENG_BANK_CY;
		} else if (e->gr.von && e->fx[ENG_FX_VERB].on) {
			best = ENG_FX_VERB;
			e->gr.vref = true;
			e->gr.von = false;
		} else if (e->gr.con && e->fx[ENG_FX_COLOR].on) {
			best = ENG_FX_COLOR;
			e->gr.cref = true;
			e->gr.con = false;
		}
	}
	/* a chord already releasing frees nothing more: the next item goes instead */
	if (e->ch.on && (e->ch.gated || e->ch.arp) && !ch_silent(&e->ch.dsp) &&
	    (best < 0 || e->ch.seq > e->fx[best].seq)) {
		c = chord_cost(e);
		nack(e, ENG_NK_GUARD); /* a held chord taken: the double flash, as a refused strike */
		ch_cancel(&e->ch.dsp, 0, 0); /* the chord is the newest: it releases now */
		chord_release(e, e->T);
		e->ch.arp = 0;
		e->ch.gated = false;
		e->cpu_fades++;
		return c;
	}
	if (best < 0) { /* nothing to fade: the brake lands now, else live goes */
		if (e->tape) {
			c = e->cfg.cost[ENG_CY_BTAPE + e->brk.st];
			tape_land(e);
		} else if (live && e->lv.vn >= 0 && e->lv.to >= 0) {
			c = e->cfg.cost[ENG_CY_LIVE];
			live_release(e);
		} else if (e->ch.on && !ch_silent(&e->ch.dsp)) {
			/* a chord's release is all that is left: it costs what the held chord did, so
			 * its tail is cut (the stems were, one by one, while it rang out)
			 */
			c = chord_cost(e);
			ch_cancel(&e->ch.dsp, 0, 0);
			for (int k = 0; k < CH_TONES; k++) {
				e->ch.dsp.t[k].stage = 0;
			}
		} else {
			return 0;
		}
		e->cpu_fades++;
		return c > 0 ? c : 1;
	}
	c = fx_cost(e, best, e->fx[best].k);
	e->fx[best].on = false;
	e->fx[best].guard = true;
	e->cpu_fades++;
	nack(e, ENG_NK_GUARD); /* an effect taken (it stays out until asked for again): the double flash */
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		for (int i = 0; s->mout && i < s->nmt; i++) {
			int tgt, id = s->mt[i].kind == MT_BREP ? ENG_FX_BREP : mt_inst(e, n, &s->mt[i], &tgt);

			s->mno |= id == best ? (uint8_t)(1u << i) : 0u;
		}
	}
	return c > 0 ? c : 1;
}

/* The guard found nothing to fade twice in a row (GDRY_BLOCKS apart at most): the overload
 * is the voices themselves. The roll stops (no new switch), the least-done crossfade's
 * incoming stem fades out (20 ms; its fader is inert until the next mix-in), else the last
 * uncut slot is cut; the double flash. A wash's level move loses its crossfade the same way and
 * is given up like one refused on its way (bk_step): the stems that went come back to the others'
 * level as the room allows, the fader to its bottom first.
 */
#define GDRY_BLOCKS ENG_MS(250)

/* A slot at half speed back to full speed, where that takes its voices off the resampler and the
 * reads fit: the one that adds the fewest reads. false: there is none.
 */
static bool shed_half(struct eng *e)
{
	int best = -1, over = eng_fx_cycles(e) - eng_fx_budget(e);
	uint64_t br = 0;

	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		if (!s->half || s->va < 0) {
			continue;
		}
		const struct eng_voice *v = &e->voice[s->va];
		uint64_t r = vrate(e->tl[v->tl].inc_q, true) >> v->sh;

		s->half = false;
		bool less = eng_fx_cycles(e) - eng_fx_budget(e) < over && room(e);

		s->half = true;
		if (less && admit(e, n, false, 0) && (best < 0 || r < br)) {
			best = n;
			br = r;
		}
	}
	if (best >= 0) {
		slot_play(e, best, e->slot[best].rev, false, true);
	}
	return best >= 0;
}

static void shed_voice(struct eng *e)
{
	int best = -1;

	if (e->roll != ROLL_OFF) {
		roll_pause(e);
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		if (s->vb >= 0 && !e->voice[s->vb].hold && (s->x.tgt > 0.0f || s->x.v > 0.0f) &&
		    (best < 0 || s->x.v < e->slot[best].x.v)) {
			best = n;
		}
	}
	if (best >= 0) {
		struct eng_slot *s = &e->slot[best];

		if (s->xown == X_BAKE) {
			e->bk.lvl = e->bk.want = (uint8_t)e->bk.cur;
			e->bk.to = -1;
			e->bk.len = 0;
			e->bk.rty = true; /* asked again: by the fader's next move, by itself after the guard's hold */
			e->gr.lad_hold = e->blk + LAD_GUARD;
			e->bk.rf = e->blk ? e->blk : 1;
			e->bk.retry = e->blk + BK_XF;
		} else {
			s->xdead = true;
		}
		s->xown = X_FADER; /* xdone frees the voice at 0 */
		s->xroll = false;
		ramp_to(&s->x, 0.0f, (uint32_t)ENG_MS(20) * ENG_BLOCK);
	} else if (!speed_back(e) && !shed_half(e)) {
		for (best = ENG_SLOTS - 1; best >= 0; best--) {
			struct eng_slot *s = &e->slot[best];

			if (s->va >= 0 && !s->cut && s->mute.tgt > 0.0f) {
				s->cut = true;
				e->gcut |= (uint8_t)(1u << best); /* it comes back by itself (tick) */
				update_mutes(e);
				break;
			}
		}
		if (best < 0) {
			return; /* everything is cut already */
		}
	}
	e->cpu_fades++;
	nack(e, ENG_NK_GUARD);
}

static void cpu_guard(struct eng *e)
{
	if (cpu_shed(e, true)) {
		if (e->gr.bon && e->gr.lad) {
			/* a ring down its ladder is not above this rung for LAD_GUARD: the rung the
			 * guard took, and what else it took is not room for the ring to come back to
			 */
			e->gr.lad_min = e->gr.lad;
			e->gr.lad_hold = e->blk + LAD_GUARD;
		}
		e->gdry = 0;
		e->gdry_at = e->blk;
		return;
	}
	e->gdry = e->gdry && e->blk - e->gdry_at <= GDRY_BLOCKS ? (uint8_t)(e->gdry + 1) : 1;
	e->gdry_at = e->blk;
	if (e->gdry >= 2) {
		shed_voice(e);
		e->gdry = 0;
	}
}

/* A tempo step landed over the cap all the same: the ring down its ladder, else the guard's
 * order, at once.
 */
static void land_fit(struct eng *e)
{
	if (!room(e) && !lad_fit(e, LAD_N - 1)) {
		cpu_guard(e);
	}
}

/* A chain load left node v (4: the split) of slot n bypassed: nack + an outcome event. */
static void refuse(struct eng *e, int n, int v)
{
	struct eng_ev ev = {.type = ENG_EV_REFUSE, .a = (uint8_t)n, .v = (uint16_t)v};

	nack(e, ENG_NK_BUSY);
	e->refusals++;
	if (e->port.trace) {
		e->port.trace(e->port.ctx, e->blk, &ev);
	}
}

/* The flavor macro of the stem slot n plays (its record, or its role's default). */
static void mac_load(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	const uint8_t *rec = NULL;

	s->nmt = 0;
	s->mkey = 0;
	if (s->mtl >= 0) {
		const struct eng_song *g = &e->tl[s->mtl].song;
		uint8_t role = g->stem[s->mstem].role;

		rec = g->stem[s->mstem].macro[0] & 1u ? g->stem[s->mstem].macro
						       : mac_def[role < 4 ? role : 2];
	}
	if (!rec) {
		return;
	}
	/* v2 (flags bit 2): 6 targets of 4 B, the zone an index into Z8 (in 1/8 of the travel);
	 * v1: 4 of 6 B, the zone in bytes
	 */
	static const uint8_t Z8[16][2] = {{0, 8}, {0, 4}, {4, 8}, {0, 2}, {2, 4}, {4, 6}, {6, 8}, {0, 6},
					  {2, 8}, {2, 6}, {0, 1}, {1, 8}, {4, 7}, {6, 7}, {7, 8}, {3, 8}};
	bool v2 = rec[0] & 4u;

	for (int i = 0; i < (v2 ? ENG_MT : 4); i++) {
		const uint8_t *b = v2 ? rec + 1 + 4 * i : rec + 1 + 6 * i;
		uint8_t kind = b[0] >> 6, par = b[0] >> 2 & 15u, cv = v2 ? b[1] & 15u : b[1] & 7u;
		uint8_t t0 = v2 ? (uint8_t)((Z8[b[1] >> 4][0] * 255 + 4) / 8) : b[2];
		uint8_t t1 = v2 ? (uint8_t)((Z8[b[1] >> 4][1] * 255 + 4) / 8) : b[3];

		t1 = !t0 && !t1 ? 255 : t1;
		if (kind == 3 || t1 <= t0 || cv > 5 || (kind == MT_NODE && par >= ENG_KNOBS) ||
		    (kind == MT_SLOT && par > SP_PAN)) {
			continue; /* empty or not valid: no target */
		}
		s->mt[s->nmt++] = (struct eng_mt){.kind = kind, .node = b[0] & 3u, .param = par,
						  .curve = cv, .t0 = t0, .t1 = t1,
						  .from = v2 ? b[2] : b[4], .to = v2 ? b[3] : b[5]};
	}
}

/* Slot n holds no chain or macro instance and no split. */
static bool slot_plain(const struct eng *e, int n)
{
	if (e->slot[n].sc || e->slot[n].blendv < 1.0f || e->slot[n].blend < 1.0f) {
		return false;
	}
	for (int id = 0; id < ENG_FX_N; id++) {
		if (e->fx[id].tgt == n && (e->fx[id].by == BY_CHAIN || e->fx[id].by == n)) {
			return false;
		}
	}
	return true;
}

/* A record whose split starts a crossover (its phase would step without the fade). */
static bool rec_xover(const uint8_t *r)
{
	struct eng_chain c;

	return eng_chain_parse(r, &c) && c.xo;
}

/* Slot n takes the chain in s->nxt: its nodes and split. The old chain's instances fade out;
 * the on-at-start nodes and the split are admitted in chain order (an instance still on this
 * slot is taken again, its params gliding over a beat). Never moves an instance.
 */
static void chain_apply(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	struct eng_chain c;
	bool cust = eng_chain_parse(s->nxt, &c);
	uint8_t want = c.xo == FX_XO_LR2 ? ENG_CY_LR2 : c.xo == FX_XO_LR4 ? ENG_CY_LR4
			: c.blend < 255 ? ENG_CY_BLEND : 0;

	memcpy(s->ch, s->nxt, sizeof(s->ch));
	s->nxtv = false;
	for (int k = 0; k < 4; k++) {
		int id;

		s->ntype[k] = c.type[k];
		s->ngrid[k] = c.grid[k];
		s->ninst[k] = -1;
		id = node_inst(e, n, k);
		if (cust) {
			memcpy(s->nparam[k], c.param[k], ENG_KNOBS);
		} else if (id >= 0) {
			memcpy(s->nparam[k], fx_def[id], ENG_KNOBS); /* the effect's defaults */
		} else {
			memset(s->nparam[k], 0, ENG_KNOBS);
		}
	}
	for (int id = 0; id < ENG_FX_N; id++) { /* the old chain's fade out, unless taken again */
		if (e->fx[id].tgt == n && e->fx[id].by == BY_CHAIN) {
			e->fx[id].on = false;
		}
	}
	s->sc = 0;
	s->split = c.split;
	s->xo = c.xo;
	s->rblend = (float)c.blend / 255.0f;
	for (int k = 0; k <= 4; k++) {
		if (k == s->split && want) {
			if (!fits(e, at_rate(e, e->cfg.cost[want]))) {
				refuse(e, n, 4); /* the split stays off: all dirty, no crossover */
				s->xo = FX_XO_OFF;
				s->rblend = 1.0f;
			} else {
				s->sc = want;
			}
		}
		if (k == 4) {
			break;
		}
		int id = node_inst(e, n, k);

		if (!(c.on >> k & 1u) || id < 0) {
			continue;
		}
		if (!latch(e, id, n, BY_CHAIN, k)) {
			refuse(e, n, k); /* busy elsewhere, or over the budget: stays bypassed */
		}
	}
	fx_split_set(&s->sp, s->xo, fx_split_hz(c.xf));
	s->blend = s->blendv = s->rblend;
	mac_load(e, n);
	s->mout = false; /* a macro out of its bottom zone engages the new nodes next block */
}

/* Un-cut after a cut gave an instance away: its chain's on-at-start nodes and its macro's (out
 * of the bottom zone) ask again; one taken meanwhile is refused (the flash), it stays bypassed.
 */
static void mac_engage(struct eng *e, int n);

static void uncut(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	struct eng_chain c;

	s->stolen = false;
	(void)eng_chain_parse(s->ch, &c);
	for (int k = 0; k < 4; k++) {
		int id = node_inst(e, n, k);

		if (c.on >> k & 1u && id >= 0 && !(e->fx[id].tgt == n && e->fx[id].on) &&
		    !latch(e, id, n, BY_CHAIN, k)) {
			refuse(e, n, k);
		}
	}
	if (s->mout) {
		s->mno = 0;
		mac_engage(e, n);
	}
}

/* A chain for slot n: at once onto a plain slot (its nodes engage with their own 20 ms fades),
 * else (or with a crossover) through the dirty-path fade.
 */
static void chain_load(struct eng *e, int n, const uint8_t *rec)
{
	struct eng_slot *s = &e->slot[n];

	memcpy(s->nxt, rec, sizeof(s->nxt));
	s->nxtv = true;
	if (s->fade) {
		s->fade = s->fade <= FADE ? (uint8_t)(2 * FADE - s->fade) : s->fade;
	} else if (slot_plain(e, n) && !rec_xover(rec)) {
		chain_apply(e, n);
	} else {
		s->fade = 2 * FADE;
	}
}

/* Curves over a target's zone: lin, exp (frequency and time knobs are exponential already, so
 * a straight knob sweep is the exponential one), sq, sqrt, step4, step8.
 */
static float mcurve(int c, float t)
{
	switch (c) {
	case 2:
		return t * t;
	case 3:
		return t > 0.0f ? fx_exp2(0.5f * fx_log2(t)) : 0.0f;
	case 4:
		return clampf((float)(int)(t * 4.0f) / 3.0f, 0.0f, 1.0f);
	case 5:
		return clampf((float)(int)(t * 8.0f) / 7.0f, 0.0f, 1.0f);
	default:
		return t;
	}
}

static float mvalue(const struct eng_mt *m, float v)
{
	float t0 = (float)m->t0 / 255.0f, t1 = (float)m->t1 / 255.0f;
	float from = (float)m->from / 255.0f, to = (float)m->to / 255.0f;
	float t = clampf((v - t0) / (t1 - t0), 0.0f, 1.0f);

	return from + (to - from) * mcurve(m->curve, t);
}

/* The instance a macro target engages, and where (-1: none). */
static int mt_inst(const struct eng *e, int n, const struct eng_mt *m, int *tgt)
{
	*tgt = n;
	if (m->kind == MT_NODE) {
		return node_inst(e, n, m->node);
	}
	if (m->kind == MT_SLOT && m->param == SP_SEND) {
		*tgt = ENG_TGT_SEND; /* the echo-verb on the send bus: shared by every slot */
		return ENG_FX_VERB;
	}
	return m->kind == MT_SLOT && m->param == SP_DJ ? ENG_FX_F1 + n : -1;
}

/* Out of the bottom zone: every node the macro touches engages, a blend target engages the
 * split (one nack per refusal).
 */
static void mac_engage(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];

	for (int i = 0; i < s->nmt; i++) {
		const struct eng_mt *m = &s->mt[i];
		int tgt, id = mt_inst(e, n, m, &tgt);
		bool ok = true;

		if (m->kind == MT_SLOT && m->param == SP_BLEND) {
			if (!s->sc && !fits(e, at_rate(e, e->cfg.cost[ENG_CY_BLEND]))) {
				ok = false;
			} else {
				s->sc = s->sc ? s->sc : ENG_CY_BLEND;
				s->mblend = true;
			}
		} else if (id >= 0) {
			ok = latch(e, id, tgt, tgt == ENG_TGT_SEND ? -1 : n, m->kind == MT_NODE ? m->node : -1);
		}
		if (!ok) {
			s->mno |= (uint8_t)(1u << i);
			nack(e, ENG_NK_BUSY);
		}
	}
}

static void mac_release(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];

	for (int id = 0; id < ENG_FX_N; id++) {
		if (e->fx[id].by == n && e->fx[id].tgt >= 0) {
			e->fx[id].on = false;
		}
	}
	for (int i = 0; i < s->nmt; i++) { /* a node on at start: back to the chain's params */
		int id = s->mt[i].kind == MT_NODE ? node_inst(e, n, s->mt[i].node) : -1;

		if (id >= 0 && e->fx[id].tgt == n && e->fx[id].by == BY_CHAIN) {
			knobs_glide(e, id, s->nparam[s->mt[i].node]);
		}
	}
	if (e->brp.slot == n) {
		br_end(e);
	}
	if (s->mblend) { /* back to the chain's resting blend */
		s->mblend = false;
		s->sc = s->sc == ENG_CY_BLEND && s->rblend >= 1.0f ? 0 : s->sc;
	}
	s->mno = 0;
	s->mbr = false;
}

static void ramp_adv(struct eng_ramp *r, uint32_t n)
{
	if (r->left <= n) {
		r->v = r->left ? r->tgt : r->v;
		r->left = 0;
	} else {
		r->v += r->dv * (float)n;
		r->left -= n;
	}
}

/* Once per block: a new stem's chain and macro, the macro value, its engage / bypass edge, its
 * targets' values. Node params move only out of the bottom zone: there a node on at start
 * keeps its chain params (the bottom is the chain as loaded).
 */
static void mac_step(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	int8_t src = s->va >= 0 ? e->voice[s->va].tl : -1;
	uint8_t stem = s->va >= 0 ? e->voice[s->va].stem : 0;

	if (src != s->mtl || stem != s->mstem) { /* a new stem: its chain and macro */
		static const uint8_t none[48];

		if (s->mout) {
			mac_release(e, n);
			s->mout = false;
		}
		s->mtl = src;
		s->mstem = stem;
		s->nmt = 0; /* inert until the chain is in */
		s->mkey = 0;
		/* a scene's stem: its chain override and macro position */
		bool sc = e->scn.pend >> n & 1u && e->scn.s[n].tl == src && e->scn.s[n].stem == stem;

		e->scn.pend &= sc ? (uint8_t)~(1u << n) : 0xFFu;
		chain_load(e, n, sc && e->scn.s[n].flags & ENG_SF_CHAIN ? e->scn.chain[n]
				 : src >= 0 ? e->tl[src].song.stem[stem].chain : none);
		if (sc) {
			ramp_to(&s->mac, (float)e->scn.s[n].mac * (1.0f / 255.0f), beat_frames(e));
		}
	}
	ramp_adv(&s->mac, ENG_BLOCK);
	float mv = e->lmac[n] != 0.0f ? clampf(s->mac.v + e->lmac[n], 0.0f, 1.0f) : s->mac.v;
	bool out = mv > MAC_BOTTOM, brz = false;

	if (out != s->mout) {
		if (out) {
			mac_engage(e, n);
		} else {
			mac_release(e, n);
		}
		s->mout = out;
	}
	/* At rest (the macro in its bottom zone, nothing refused or loaded since): the targets
	 * give what they gave last block, no instance is touched: the values are kept.
	 */
	int8_t pn = src >= 0 ? e->tl[src].song.stem[stem].pan : 0;
	uint32_t key = 0x80000000u | (uint32_t)(uint8_t)pn << 16 | (uint32_t)s->mno << 8 | s->nmt;

	if (!out && !s->mbr && !s->mblend && s->mkey == key) {
		s->send = 0.0f;
		s->dj = s->rdj;
		s->pan = s->rpan;
		s->blend = s->rblend;
		return;
	}
	s->send = 0.0f;
	s->dj = 0.0f;
	s->pan = src >= 0 ? (float)e->tl[src].song.stem[stem].pan * (1.0f / 31.0f) : 0.0f;
	s->blend = s->mblend ? s->blend : s->rblend;
	for (int i = 0; i < s->nmt; i++) {
		const struct eng_mt *m = &s->mt[i];
		float v = out ? mvalue(m, mv) : (float)m->from / 255.0f;
		int tgt, id = mt_inst(e, n, m, &tgt);

		if (s->mno >> i & 1u) {
			continue; /* refused: inert until the macro is back at the bottom */
		}
		if (m->kind == MT_BREP) {
			brz = out && mv > (float)m->t0 / 255.0f;
			if (brz && !s->mbr && !latch(e, ENG_FX_BREP, n, n, -1)) {
				s->mno |= (uint8_t)(1u << i);
				nack(e, ENG_NK_BUSY);
				brz = false;
				continue;
			}
			if (brz) {
				e->fx[ENG_FX_BREP].k[0] = v;
			}
		} else if (m->kind == MT_SLOT && m->param == SP_BLEND) {
			s->blend = s->mblend ? v : s->blend;
		} else if (m->kind == MT_SLOT && m->param == SP_SEND) {
			const struct eng_inst *x = &e->fx[ENG_FX_VERB];

			if (v > 0.0f && !(x->tgt == ENG_TGT_SEND && x->on) &&
			    !latch(e, ENG_FX_VERB, ENG_TGT_SEND, -1, -1)) { /* the bus idled meanwhile */
				s->mno |= (uint8_t)(1u << i);
				nack(e, ENG_NK_BUSY);
				continue;
			}
			s->send = v;
		} else if (m->kind == MT_SLOT) {
			float u = v * 255.0f - 128.0f; /* bipolar knob, 128 = off */

			u = u < 0.0f ? u / 128.0f : u / 127.0f;
			if (m->param == SP_PAN) { /* an offset on the stem's pan: the whole width */
				s->pan = clampf(s->pan + 2.0f * u, -1.0f, 1.0f);
			} else {
				s->dj = u;
			}
		} else if (out && id >= 0 && e->fx[id].tgt == n && !knob_set(e, id, m->param, v)) {
			s->mno |= (uint8_t)(1u << i); /* a dearer filter mode over the budget */
			nack(e, ENG_NK_CPU);
		}
	}
	if (brz != s->mbr) { /* the beat repeat target's zone: engage on the grid, release now */
		struct eng_inst *x = &e->fx[ENG_FX_BREP];

		if (brz) {
			trigger(e, A_BREP, (int8_t)n, e->M);
		} else if (x->tgt == n && x->by == n) {
			x->on = false;
			unqueue(e, A_BREP, n);
			if (e->brp.slot == n) {
				br_end(e);
			}
		}
		s->mbr = brz;
	}
	s->mkey = 0;
	if (!out && !s->mbr && !s->mblend && s->send == 0.0f && s->mno == (uint8_t)(key >> 8)) {
		s->mkey = key; /* (a send above 0 at rest asks for its bus every block: not kept) */
		s->rdj = s->dj;
		s->rpan = s->pan;
	}
}

void eng_chain_set(struct eng *e, int n, const uint8_t *rec)
{
	struct eng_slot *s;

	if (n < 0 || n >= ENG_SLOTS) {
		return;
	}
	s = &e->slot[n];
	if (s->mout) {
		mac_release(e, n);
		s->mout = false;
	}
	s->nmt = 0;
	s->mkey = 0;
	chain_load(e, n, rec);
}

/* Phase 0..1 of master frame m in a period (Q32.32 frames) from the bar line. */
static float clock_phase(const struct eng *e, int64_t m, uint64_t per)
{
	int64_t x = (int64_t)((uint64_t)m << 32) - bar_org(e);
	int64_t r = x % (int64_t)per;

	r += r < 0 ? (int64_t)per : 0;
	return (float)(uint64_t)(r >> 16) / (float)(per >> 16);
}

/* An instance's knobs into its DSP for this block (engage gain in tenths). */
static void fx_set(struct eng *e, int id)
{
	struct eng_inst *x = &e->fx[id];
	const float *k = x->k;
	float eg = 0.1f * (float)x->egn, kl[ENG_KNOBS];
	uint64_t beat = beat_or_nominal(e);

	for (int i = 0; i < e->nlk; i++) { /* a lane moves one of its knobs this block */
		if (e->lk[i].id == id) {
			for (int p = 0; p < ENG_KNOBS; p++) {
				kl[p] = knob(e, id, p);
			}
			k = kl;
			break;
		}
	}
	x->quiet = false;
	if (id <= ENG_FX_FM) {
		struct fx_filter *f = &e->filt[id];
		int zone = clampf(k[3] * 5.0f, 0.0f, 4.0f) >= 4.0f ? 4 : (int)(k[3] * 5.0f);
		uint64_t bar = beat * e->bpb;
		uint64_t per = zone >= 2 ? bar << (zone - 2) : bar >> (2 - zone); /* 1/4 .. 4 bars */
		int mode = (int)(k[4] * 255.0f + 0.5f);

		f->f1 = k[0];
		f->f2 = k[1];
		f->lfo_d = k[2];
		f->lfo_r = k[3];
		f->mode = (uint8_t)(mode > FX_MIDS ? FX_LPHP : mode);
		f->sw = k[5];
		f->mix = k[8];
		f->dj = id < ENG_FX_FM ? e->slot[id].dj : 0.0f;
		fx_filter_set(f, k[2] > 0.0f ? clock_phase(e, e->M, per) : 0.0f, eg);
		x->quiet = fx_filter_quiet(f);
	} else if (id <= ENG_FX_COLOR2) {
		struct fx_color *c = &e->color[id - ENG_FX_COLOR];

		c->drive = k[0];
		c->wow = k[1];
		c->crush = k[2];
		c->tone = k[3];
		c->noise = k[4];
		c->mix = k[8];
		fx_color_set(c, eg);
	} else if (id == ENG_FX_VERB) {
		e->verb.decay = k[0];
		e->verb.tone = k[1];
		e->verb.smear = k[2];
		e->verb.time = k[3];
		e->verb.mix = k[8];
		e->verb.wet_only = x->tgt == ENG_TGT_SEND;
		fx_verb_set(&e->verb, eg);
	} else if (id == ENG_FX_WAH) {
		static const uint8_t num[4] = {1, 1, 2, 0}; /* 1/2 beat, 1, 2 beats, 1 bar */
		int z = (int)clampf((k[3] - 0.5f) * 8.0f, 0.0f, 3.0f);
		uint64_t per = z == 3 ? beat * e->bpb : z == 0 ? beat / 2 : beat * num[z];

		e->wah.sens = k[0];
		e->wah.range = k[1];
		e->wah.q = k[2];
		e->wah.mode = k[3];
		e->wah.mix = k[8];
		fx_wah_set(&e->wah, clock_phase(e, e->M, per), eg);
	} else if (id == ENG_FX_DUCK) {
		e->duck.depth = k[0];
		e->duck.rel = k[1];
		e->duck.key = k[2];
		e->duck.mode = k[3];
		fx_duck_set(&e->duck, eg);
	} else if (id == ENG_FX_SHIFT || id == ENG_FX_SHIFT2) {
		struct fx_shift *s = &e->shift[id - ENG_FX_SHIFT];

		s->bend = k[0];
		s->glide = k[1];
		s->iv2 = k[2];
		s->mix = k[3];
		fx_shift_set(s, eg);
	} else if (id == ENG_FX_GRAIN) {
		struct fx_grain *g = &e->grain;

		g->speed = k[0];
		g->pitch = k[1];
		g->size = k[2];
		g->spread = k[3];
		g->fb = k[4];
		g->tone = k[5];
		g->mix = k[8];
		g->vs = x->tgt < ENG_SLOTS && e->slot[x->tgt].half ? 0.5f : 1.0f;
		g->prev = g->poct = 0.0f;
		g->ov = e->cfg.pads == ENG_PAD_GRAIN && x->tgt == ENG_TGT_MASTER
				? (uint8_t)(1 + (e->gr.p[ENG_GP_DENS] * 7 + 127) / 255) : 0;
		g->keep = g->ov ? (float)e->gr.p[ENG_GP_KEEP] * (1.0f / 255.0f) : 0.0f;
		fx_grain_set(g, eg);
		if (e->cfg.pads == ENG_PAD_GRAIN && x->tgt == ENG_TGT_MASTER) {
			/* the mode: f1 is the playhead (top: at the write head, bottom: a window back) */
			float max = (float)(FX_GRAIN_LEN - 2 * FX_GRAIN_BLK), base = (1.0f - k[0]) * max;

			/* the scan: below 1x the read point falls behind the playhead, a 2 ms block's
			 * share each block the window is written; at the window's oldest audio it
			 * turns around and comes back as fast, and turns again at the playhead: it
			 * never jumps (the grains playing go on; the next spawn on the way back) and
			 * stays behind the write head, the window rolling on under it
			 */
			if (!g->frozen && !g->hold) {
				float d = (float)(255 - e->gr.p[ENG_GP_SCAN]) * (FX_GRAIN_BLK / 255.0f);

				e->gr.lag += e->gr.lback ? -d : d;
			}
			if (e->gr.lag >= max - base) {
				e->gr.lag = max - base;
				e->gr.lback = true;
			} else if (e->gr.lag <= 0.0f) {
				e->gr.lag = 0.0f;
				e->gr.lback = false;
			}
			/* the drift: a new place to head for every 256 ms, approached over ~200 ms */
			if (!(e->blk & 127u)) {
				e->gr.drt = (float)(int32_t)fx_rng(&g->rng) * (1.0f / 2147483648.0f);
			}
			e->gr.dr += 0.01f * (e->gr.drt - e->gr.dr);
			float c = (float)g->w - clampf(base + e->gr.lag + e->gr.dr * (float)e->gr.p[ENG_GP_DRIFT] *
						       (0.25f / 255.0f) * max, 0.0f, max);

			g->prev = (float)e->gr.p[ENG_GP_REV] * (1.0f / 255.0f);
			g->poct = (float)e->gr.p[ENG_GP_OCT] * (1.0f / 255.0f);
			/* within the block the center rides with the write head: grains spawned
			 * mid-block stay in phase with the others
			 */
			g->rate = !g->frozen && !g->hold ? 24000.0f / FX_FS : 0.0f;
			g->c = c < 0.0f ? c + (float)FX_GRAIN_LEN : c;
		}
	} else { /* beat repeat: its low-pass closes an octave per repeat at full */
		float fc = 20000.0f * fx_exp2(-(float)e->brp.n * k[3]);

		e->brp.lpc = 1.0f - fx_exp2(-9.0647202f * fc / FX_FS);
		x->quiet = k[3] <= 0.0f || e->brp.slot != x->tgt;
	}
}

/* The band bank's block, after the grains on the master (their tap its input): the bands on the
 * lead's key and tuning, the waves stepped or locked to the bar. Its wet falls over one more
 * block when the bank or the grains go.
 */
static void gr_bank(struct eng *e, float *l, float *r, int nb)
{
	struct fx_bank *b = &e->bank;
	const struct eng_tl *t = e->lead >= 0 ? &e->tl[e->lead] : NULL;
	const uint8_t *v = e->gr.p + ENG_GP_BANK;
	uint8_t key = t && t->used ? (uint8_t)(t->song.key | (t->song.nokey ? 0x40u : 0u)) : 0x40u;

	if (key != e->gr.bkey) {
		fx_bank_key(b, key & 15u, key >> 7, key >> 6 & 1u);
		e->gr.bkey = key;
	}
	b->base = t && t->used ? 1200.0f * fx_log2((float)t->inc_q * (1.0f / 4294967296.0f)) +
				 (t->nt.st == 2 ? (float)t->nt.tune : 0.0f) : 0.0f;
	b->pitch = (float)v[ENG_BK_PITCH] * (1.0f / 255.0f);
	b->decay = (float)v[ENG_BK_DECAY] * (1.0f / 255.0f);
	b->tone = (float)v[ENG_BK_TONE] * (1.0f / 255.0f);
	b->waves = (float)v[ENG_BK_WAVES] * (1.0f / 255.0f);
	b->noise = (float)v[ENG_BK_NOISE] * (1.0f / 255.0f);
	b->nrate = (float)v[ENG_BK_NRATE] * (1.0f / 255.0f);
	b->wet = e->gr.bon && (bk_n(e) ? !(e->bk.swc >> 3 & 1u) : e->fx[ENG_FX_GRAIN].on) ? clampf((float)v[ENG_BK_WET] * (1.0f / 255.0f) * (1.0f + e->mv_ring), 0.0f, 1.0f) : 0.0f;
	/* no band driven (the ladder's last step): the wet out and in with the bands' fade */
	e->gr.bduck = clampf(e->gr.bduck + (b->drv ? -1.0f : 1.0f) / FX_BANK_FADE, 0.0f, 1.0f);
	b->wet *= 1.0f - e->gr.bduck;
	if (v[ENG_BK_WRATE] >= 128) {
		b->ph = clock_phase(e, e->M, beat_or_nominal(e) * 16u >> ((v[ENG_BK_WRATE] - 128) >> 4));
	} else {
		b->ph += 0.002f * 0.05f * fx_exp2(7.64f * (float)v[ENG_BK_WRATE] * (1.0f / 127.0f));
		b->ph -= b->ph >= 1.0f ? 1.0f : 0.0f;
	}
	fx_bank_set(b, 1.0f);
	if (!b->drv && !b->live && b->w0 == 0.0f && b->w1 == 0.0f) {
		return; /* at rest on the ladder's last step */
	}
	fx_bank_run(b, l, r, nb);
}

static void fx_run(struct eng *e, int id, float *l, float *r)
{
	const struct eng_inst *x = &e->fx[id];

	int nb = ENG_BLOCK >> e->hs;

	if (x->quiet) {
		return;
	}
	if (id <= ENG_FX_FM) {
		fx_filter_run(&e->filt[id], l, r, nb);
	} else if (id <= ENG_FX_COLOR2) {
		fx_color_run(&e->color[id - ENG_FX_COLOR], l, r, nb);
	} else if (id == ENG_FX_VERB) {
		fx_verb_run(&e->verb, l, r, nb);
	} else if (id == ENG_FX_WAH) {
		fx_wah_run(&e->wah, l, r, nb);
	} else if (id == ENG_FX_DUCK) {
		uint64_t beat = beat_or_nominal(e);

		fx_duck_run(&e->duck, e->duck.mode < 0.5f ? e->key : NULL, clock_phase(e, e->M, beat),
			    clock_phase(e, e->M + ENG_BLOCK, beat), l, r, nb);
	} else if (id == ENG_FX_SHIFT || id == ENG_FX_SHIFT2) {
		fx_shift_run(&e->shift[id - ENG_FX_SHIFT], l, r, nb);
	} else if (id == ENG_FX_GRAIN) {
		if (e->gwr && !e->gcap) { /* its own input, at the node */
			ST_IN();
			fx_grain_write(&e->grain, l, r, nb);
			ST_OUT(ENG_ST_GWRITE);
		}
		bool bank = x->tgt == ENG_TGT_MASTER && (e->gr.bon || e->bank.w1 > 0.0f);

		e->grain.tap = bank ? e->bank.in : NULL;
		fx_grain_run(&e->grain, l, r, nb);
		if (bank) {
			ST_IN();
			gr_bank(e, l, r, nb);
			ST_OUT(ENG_ST_BANK);
		}
	} else {
		float a = e->brp.lpc, w = 0.1f * (float)x->egn;

		for (int i = 0; i < nb; i++) {
			e->brp.lp[0] += a * (l[i] - e->brp.lp[0]);
			e->brp.lp[1] += a * (r[i] - e->brp.lp[1]);
			l[i] += w * (e->brp.lp[0] - l[i]);
			r[i] += w * (e->brp.lp[1] - r[i]);
		}
	}
}

#ifdef CONFIG_SP1LL_STAGE_PROF
/* the stage profile: each instance's own run */
static void fx_run_st(struct eng *e, int id, float *l, float *r)
{
	ST_IN();
	fx_run(e, id, l, r);
	ST_OUT(ENG_ST_FX + id);
}
#define fx_run fx_run_st
#endif

/* The split path runs: a split cost charged, a blend off 1 (or gliding back) or a fade. */
static bool split_on(const struct eng_slot *s)
{
	return s->sc || s->fade || s->fg0 < 1.0f || s->blend < 1.0f || s->blendv < 1.0f;
}

/* Slot n's chain this block: the fade, the clean path's alignment (the fixed latency of the
 * engaged nodes after the split: a color's wow line center, 1 + 66 wow frames).
 */
static void chain_step(struct eng *e, int n)
{
	struct eng_slot *s = &e->slot[n];
	int d = 0;

	if (s->fade) {
		int f = s->fade;

		if (f == FADE && s->nxtv) {
			chain_apply(e, n);
		}
		s->fg0 = (float)(f > FADE ? f - FADE : FADE - f) / FADE;
		s->fg1 = (float)(f > FADE ? f - FADE - 1 : FADE + 1 - f) / FADE;
		s->fade--;
	}
	for (int k = s->split; k < 4; k++) {
		int id = s->ninst[k];

		if (id >= ENG_FX_COLOR && id <= ENG_FX_COLOR2 && e->fx[id].tgt == n) {
			d += (int)(1.5f + 66.0f * e->fx[id].k[1] * (e->hs ? 0.5f : 1.0f));
		}
	}
	int dmax = (ENG_BLOCK >> e->hs) - 1;

	s->sp.d = (uint8_t)(d < dmax ? d : dmax);
}

/* ---- modulation lanes ---- */

/* No set record: 4 shape lanes (1 bar, a smooth ramp), unbound. */
static const uint8_t lane_def[ENG_LANE_REC] = {ENG_LS_SHAPE, 2, 0, ENG_LB_NONE, 0, 0, 0,
					       0, 85, 170, 255, 255};

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

static int zone5(uint8_t f)
{
	return f * 5 / 256;
}

/* One-pole coefficient per 2 ms block for a time constant of ms (0: at once). */
static float pole(float ms)
{
	return ms > 0.0f ? 1.0f - fx_exp2(-2.8853901f / ms) : 1.0f;
}

/* A lane's period, Q32.32 master frames: 4 bars, 2 bars, 1 bar, 1/2 .. 1/32 note; triplet 2/3. */
static uint64_t lane_per(const struct eng *e, uint8_t rate)
{
	uint64_t beat = beat_or_nominal(e), bar = beat * e->bpb;
	int i = rate & 7;
	uint64_t p = i <= 2 ? bar << (2 - i) : beat << 1 >> (i - 3);

	return rate & 8u ? p / 3 * 2 : p;
}

static float rnd01(uint32_t *s)
{
	return (float)(fx_rng(s) >> 8) * (1.0f / 16777216.0f);
}

/* The drawn cycle at phase ph: step (each point a quarter) crossfaded by the morph to the
 * periodic Hermite through the 4 points.
 */
static float lane_shape(const uint8_t *r, float ph)
{
	float q = ph * 4.0f, p[4];
	int i = (int)q & 3;
	float t = q - (float)(int)q;

	for (int j = 0; j < 4; j++) {
		p[j] = (float)r[7 + j] * (1.0f / 255.0f);
	}
	float sm = hermite(p[(i + 3) & 3], p[i], p[(i + 1) & 3], p[(i + 2) & 3], t);

	return clampf(p[i] + (float)r[11] * (1.0f / 255.0f) * (sm - p[i]), 0.0f, 1.0f);
}

/* The lane's offset on its binding: base + depth x (source - 0.5) x range, follower and
 * envelope depth x source x range (0 = no change). Range 1, the DJ value's 2 (-1..1).
 */
static float lane_off(const struct eng_lane *L)
{
	float d = (float)(int8_t)L->rec[2] * 0.125f *
		  (L->rec[3] == ENG_LB_DJ || L->rec[3] == ENG_LB_PAN ? 2.0f : 1.0f);

	return L->rec[0] == ENG_LS_FOLLOW || L->rec[0] == ENG_LS_ENV ? d * L->v : d * (L->v - 0.5f);
}

static bool lane_valid(const uint8_t *r)
{
	int8_t d = (int8_t)r[2];

	return r[0] >= ENG_LS_SHAPE && r[0] <= ENG_LS_ENV && d != 0 && d >= -8 && d <= 8 &&
	       r[3] >= ENG_LB_VOL && r[3] <= ENG_LB_PAN &&
	       (r[4] < ENG_SLOTS || (r[4] == ENG_SLOTS && (r[3] <= ENG_LB_BLEND || r[3] == ENG_LB_PAN)) ||
		(r[4] == ENG_SLOTS && r[3] == ENG_LB_NODE && r[5] >= 1 && r[5] <= 6)) &&
	       (r[5] < 4 || r[4] == ENG_SLOTS) && r[6] < (r[3] == ENG_LB_CHORD ? 2 : ENG_KNOBS);
}

/* A master node binding's instance: the effect of node type t (1-6) on the master. */
static int lane_master(uint8_t t)
{
	static const int8_t id[7] = {-1, ENG_FX_FM, ENG_FX_COLOR, ENG_FX_GRAIN, ENG_FX_VERB,
				     ENG_FX_WAH, ENG_FX_SHIFT};

	return t <= 6 ? id[t] : -1;
}

/* Cycles per frame of the lanes that run (eng_fx_cycles). */
static int lane_cost(const struct eng *e)
{
	const uint16_t *cy = e->cfg.cost;
	unsigned bl = 0;
	int c = __builtin_popcount(e->fmask) * cy[ENG_CY_FOLLOW];

	for (int i = 0; i < ENG_LANES; i++) {
		const uint8_t *r = e->lane[i].rec;

		if (!e->lane[i].on) {
			continue;
		}
		c += cy[ENG_CY_LANE] +
		     (r[4] == ENG_SLOTS && r[3] != ENG_LB_NODE ? 3 * cy[ENG_CY_LBIND] : 0);
		bl |= r[3] == ENG_LB_BLEND ? (r[4] == ENG_SLOTS ? 15u : 1u << r[4]) : 0u;
	}
	for (int i = 0; i < ENG_MOVERS; i++) { /* a mover: a lane's, on every slot where it moves the stems */
		bool stems = e->mv[i].target <= ENG_MT_FILTER; /* (those move what reads a bake: nothing with the wash down) */

		c += !e->mv[i].on || (stems && !bk_up(e) && !e->mv_ask) ? 0 : cy[ENG_CY_LANE] + (stems ? 3 * cy[ENG_CY_LBIND] : 0);
	}
	for (int n = 0; n < ENG_SLOTS; n++) { /* a blend on a slot with no split runs the split */
		c += bl >> n & 1u && !e->slot[n].sc ? cy[ENG_CY_BLEND] : 0;
	}
	return c;
}

/* The runtime state from the record (attack / release, the random stream). */
static void lane_reset(struct eng *e, int i)
{
	struct eng_lane *L = &e->lane[i];
	const uint8_t *r = L->rec;
	float a = (float)r[13] * (1.0f / 255.0f), d = (float)r[14] * (1.0f / 255.0f);

	if (r[0] == ENG_LS_FOLLOW) { /* attack 2-200 ms, release 10 ms-2 s, time constants */
		L->ca = pole(2.0f * fx_exp2(6.643856f * a));
		L->cr = pole(10.0f * fx_exp2(7.643856f * d));
	} else { /* envelope: 0 -> 1 in 0-500 ms, down to 1 % in 10 ms-4 s */
		L->ca = pole(500.0f * a * a / 1.6094379f);
		L->cr = 1.0f - pole(10.0f * fx_exp2(8.643856f * d) / 4.6051702f);
	}
	L->rng = e->cfg.seed ^ 0x85EBCA77u * (uint32_t)(i + 7); /* consumer ids 7-10 */
	L->ra = rnd01(&L->rng);
	L->rb = rnd01(&L->rng);
	L->v = L->env = 0.0f;
	L->est = 0;
	L->idle = false;
	L->k = INT64_MIN;
}

void eng_wash_cfg(struct eng_cfg *c, const uint8_t *set)
{
	c->wsc_two = set[173] == 2;
	c->wsc_on = set[173] == 1 || c->wsc_two;
	c->w_ramp = set[174] <= 64 ? set[174] : 0;
	c->w_entry = set[175] <= 8 ? set[175] : 0;
	c->w_grp = set[500] == 2;
	for (int i = 0; i < 2; i++) { /* the ring; then the color and the space; the color's noise */
		memcpy(c->wsc[i], set + 178 + 7 * i, 7);
		memcpy(c->wsc[i] + 7, set + 479 + 9 * i, 9);
		c->wsc[i][16] = set[497 + 2 * i];
	}
}

/* What a binding needs latched: the slots' DJ filters, the echo-verb on the send bus. */
static bool lane_latch(struct eng *e, const uint8_t *r)
{
	int a = r[4] < ENG_SLOTS ? r[4] : 0, b = r[4] < ENG_SLOTS ? r[4] : ENG_SLOTS - 1;
	unsigned got = 0;

	e->nk.over = 0;
	if (r[3] == ENG_LB_SEND) {
		return latch(e, ENG_FX_VERB, ENG_TGT_SEND, -1, -1);
	}
	if (r[3] == ENG_LB_NODE && r[4] == ENG_SLOTS) { /* "all": that effect on the master */
		return lane_master(r[5]) >= 0 && latch(e, lane_master(r[5]), ENG_TGT_MASTER, -1, -1);
	}
	for (int n = a; r[3] == ENG_LB_DJ && n <= b; n++) {
		bool was = e->fx[ENG_FX_F1 + n].tgt == n;

		if (!latch(e, ENG_FX_F1 + n, n, -1, -1)) {
			for (int m = a; m < n; m++) { /* let go of what this lane latched */
				e->fx[ENG_FX_F1 + m].on = !(got >> m & 1u);
			}
			return false;
		}
		got |= was ? 0u : 1u << n;
	}
	return true;
}

/* The wash's movers from the set's settings (cfg.mv), admitted in order like the lanes: a mover's
 * cycles (the ring down its ladder first); refused: the nack, and that mover is off. A mover on
 * a device moves the amount the hand set and brings nothing up, so it asks for no more than its
 * own cycles. One on the stems moves what reads a bake: with the wash down it does nothing and
 * costs nothing (lane_cost; the filter's DJ filters: mov_filters), so it is asked for here as
 * with the wash up (mv_ask): its cycles, and for the first filter mover a DJ filter a slot.
 */
static void movers_set(struct eng *e)
{
	const uint8_t *rec = e->cfg.mv;
	bool filters = false;

	for (int i = 0; i < ENG_MOVERS; i++) {
		struct eng_mover *m = &e->mv[i];
		uint8_t a = rec[2 * i], b = rec[2 * i + 1];
		float sec = 0.3f * fx_exp2((float)(b >> 3) * (7.643856f / 31.0f)); /* 0.3 s x 200^(n / 31) */

		m->shape = a & 7u;
		m->target = b & 7u;
		m->amt = (float)(a >> 3) * (1.0f / 31.0f);
		m->inc = (uint32_t)(4294967296.0f * ENG_BLOCK / (sec * ENG_RATE));
		m->on = e->cfg.pads == ENG_PAD_GRAIN && m->shape >= ENG_MV_SINE && m->shape <= ENG_MV_RANDOM && m->target >= ENG_MT_LEVEL &&
			m->target <= ENG_MT_RING && a >> 3;
		e->mv_ask = true;
		bool dj = m->on && m->target == ENG_MT_FILTER && !filters;
		bool ok = !m->on || (lad_fit(e, LAD_LOW) && (!dj || fits(e, ENG_SLOTS * at_rate(e, e->cfg.cost[ENG_CY_FILTER]))));

		e->mv_ask = false;
		filters = filters || (dj && ok);
		if (!ok) {
			m->on = false;
			e->refusals++;
			nack(e, ENG_NK_BUSY);
		}
	}
}

void eng_lanes_set(struct eng *e, const uint8_t *set)
{
	bool ok = set && !memcmp(set, ENG_SET_MAGIC, 8) && rd32(set + 508) == eng_crc32(set, 508);
	uint8_t tr = ok ? set[72] : 0, fl = ok ? set[73] : 0;

	e->set_id = ok ? rd32(set + 508) : 0;
	if (ok) { /* the settings: 0 keeps the device's own */
		struct eng_cfg *c = &e->cfg;
		uint32_t proj = rd32(set + 80);

		c->snap_on = set[74] == 1 ? ENG_SNAP_FULL : set[74] == 2 ? ENG_SNAP_OFF :
			     set[74] == 3 ? ENG_SNAP_LOOSE : c->snap_on;
		c->swing = set[168] && set[168] <= 5 ? (uint8_t)(set[168] - 1) : c->swing;
		c->snap_grid = set[75] && set[75] <= ENG_GRIDS ? (uint8_t)(set[75] - 1) : c->snap_grid;
		c->late_ms = set[76] ? set[76] : c->late_ms;
		c->rocker_hold = set[77] == 1 || set[77] == 2 ? (uint8_t)(set[77] - 1) : c->rocker_hold;
		c->chord_src = set[78] && set[78] <= 3 ? (uint8_t)(set[78] - 1) : c->chord_src;
		c->pickup_hint = set[79] ? set[79] == 1 : c->pickup_hint;
		c->grain_mono = set[84] ? set[84] == 2 : c->grain_mono;
		c->mrec = set[89] ? set[89] == 1 : c->mrec;
		c->scene_take = set[91] && set[91] <= 3 ? (uint8_t)(set[91] - 1) : c->scene_take;
		c->vroute = set[95] <= ENG_VR_NO_DN ? set[95] : ENG_VR_STOCK;
		/* 0 = default; a mode this firmware does not play: the default */
		c->pads = set[164] >= 1 && set[164] <= 1 + ENG_PAD_GRAIN && set[164] - 1 != ENG_PAD_STAB &&
				  set[164] - 1 != ENG_PAD_PITCH ? (uint8_t)(set[164] - 1) : ENG_PAD_CHORDS;
		c->ghold = set[176] == 2;
		c->gbars = set[177] >= 2 && set[177] <= 3 ? (uint8_t)(set[177] - 1) : 0;
		eng_wash_cfg(c, set);
		memcpy(c->gmac, set + 192, sizeof(c->gmac));
		c->rk_tap = set[165] == 1 ? ENG_RT_LEN : ENG_RT_CUE;
		c->fn_brake = set[172] == 2; /* 0 and 1: off */
		c->rk_atap = set[166] >= 1 && set[166] <= 1 + ENG_RA_OCT ? (uint8_t)(set[166] - 1) : ENG_RA_STRUM;
		c->rocker_hold = set[167] == 2 ? ENG_HOLD_RATCHET : c->rocker_hold;
		c->ch_wide = set[169] == 2; /* 0 (a set from before it) and 1: steps */
		c->ch_cut = set[170] == 2; /* 0 (a set from before it) and 1: off */
		c->ch_f3 = set[171] == 2 ? ENG_F3_FILTER : ENG_F3_BEND; /* 0 and 1: bend */
		if (proj != e->proj) {
			e->proj = proj; /* the master: every gridded song plays at it */
			if (e->lead >= 0) {
				set_lead(e, e->lead, false);
			}
		}
	}
	e->tr_ratio = fx_exp2((float)(tr ? tr : 12) * 0.5f / 6.0205999f);
	e->tr_floor = 32768.0f * fx_exp2(-(float)(fl ? fl : 40) / 6.0205999f);
	e->fmask = 0;
	e->draw.drawn = 0;
	for (int i = 0; i < ENG_LANES; i++) {
		e->lane[i].on = false;
		memcpy(e->lane[i].rec, ok ? set + 8 + ENG_LANE_REC * i : lane_def, ENG_LANE_REC);
		lane_reset(e, i);
	}
	for (int i = 0; i < ENG_LANES; i++) { /* admitted in order, like latches */
		struct eng_lane *L = &e->lane[i];
		const uint8_t *r = L->rec;
		uint8_t fm = e->fmask;
		int z = zone5(r[12]);

		if (!lane_valid(r)) {
			continue;
		}
		e->fmask |= r[0] == ENG_LS_FOLLOW ? 1u << z : r[0] == ENG_LS_ENV && z ? 1u << (z - 1) : 0u;
		L->on = true;
		if (!cpu_ok(e) || !lane_latch(e, r)) {
			L->on = false;
			e->fmask = fm;
			e->refusals++;
			nack(e, ENG_NK_BUSY);
		}
	}
	memset(e->cfg.mv, 0, sizeof(e->cfg.mv));
	if (ok) {
		memcpy(e->cfg.mv, set + 501, sizeof(e->cfg.mv));
	}
	movers_set(e);
}

/* A scene's lane override: lane i takes record r (the device draw on it is dropped), admitted
 * like a latch (refused: the lane stays off, nack).
 */
static void lane_load(struct eng *e, int i, const uint8_t *r)
{
	struct eng_lane *L = &e->lane[i];
	uint8_t fm = 0;

	L->on = false;
	memcpy(L->rec, r, ENG_LANE_REC);
	lane_reset(e, i);
	e->draw.drawn &= (uint8_t)~(1u << i);
	for (int k = 0; k < ENG_LANES; k++) { /* the followed sources of the lanes that run */
		const uint8_t *q = e->lane[k].rec;
		int z = zone5(q[12]);

		if (e->lane[k].on || (k == i && lane_valid(q))) {
			fm |= q[0] == ENG_LS_FOLLOW ? 1u << z : q[0] == ENG_LS_ENV && z ? 1u << (z - 1) : 0u;
		}
	}
	if (!lane_valid(r)) {
		return;
	}
	uint8_t was = e->fmask;

	e->fmask = fm;
	L->on = true;
	if (!cpu_ok(e) || !lane_latch(e, r)) {
		L->on = false;
		e->fmask = was;
		e->refusals++;
		nack(e, ENG_NK_BUSY);
	}
}

void eng_draws_pack(const struct eng *e, uint8_t *b)
{
	memset(b, 0, ENG_DRAWS);
	memcpy(b, "SLD1", 4);
	wr32(b + 4, e->set_id);
	for (int i = 0; i < ENG_LANES; i++) {
		uint8_t *d = b + 8 + 8 * i;
		const uint8_t *r = e->lane[i].rec;

		memcpy(d, r + 7, 5); /* p1-p4, morph */
		d[5] = r[1];
		d[6] = (uint8_t)(e->draw.drawn >> i & 1u);
	}
	wr32(b + 40, eng_crc32(b, 40));
}

bool eng_draws_load(struct eng *e, const uint8_t *b, uint32_t len)
{
	bool any = false;

	if (len < ENG_DRAWS || memcmp(b, "SLD1", 4) || rd32(b + 40) != eng_crc32(b, 40) ||
	    rd32(b + 4) != e->set_id) {
		return false;
	}
	for (int i = 0; i < ENG_LANES; i++) {
		const uint8_t *d = b + 8 + 8 * i;
		uint8_t *r = e->lane[i].rec;

		if (d[6] & 1u) {
			memcpy(r + 7, d, 5);
			r[1] = d[5] & 15u;
			e->draw.drawn |= (uint8_t)(1u << i);
			any = true;
		}
	}
	return any;
}

/* Once per block, before the macros: the followers take the last block's peaks; each lane's
 * source value at the master clock (phase from the bar line, Q32.32: bar-locked however long
 * it runs); the macro offsets.
 */
static void lanes_step(struct eng *e)
{
	int64_t x = (int64_t)((uint64_t)e->M << 32) - (e->beat_q ? bar_org(e) : 0);

	for (int s = 0; s < 5; s++) {
		struct eng_fol *f = &e->fol[s];

		if (!(e->fmask >> s & 1u)) {
			continue;
		}
		f->lvl = f->pk > 0.0f ? clampf(1.0f + 0.12542916f * (fx_log2(f->pk) - 15.0f), 0.0f, 1.0f)
				      : 0.0f;
		f->fast += 0.63212056f * (f->pk - f->fast); /* 2 ms */
		f->trig = f->fast > e->tr_ratio * f->slow && f->fast > e->tr_floor &&
			  (int32_t)(e->blk - f->hold) >= 0;
		f->slow += 0.019801327f * (f->pk - f->slow); /* 100 ms */
		f->hold = f->trig ? e->blk + ENG_MS(50) : f->hold;
		f->pk = 0.0f;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->lmac[n] = 0.0f;
	}
	for (int i = 0; i < ENG_LANES; i++) {
		struct eng_lane *L = &e->lane[i];
		const uint8_t *r = L->rec;

		if (!L->on) {
			continue;
		}
		int64_t per = (int64_t)lane_per(e, r[1]), k = floordiv(x, per);
		float ph = (float)(uint64_t)((x - k * per) >> 16) / (float)(uint64_t)(per >> 16);
		bool step = L->k != INT64_MIN && k > L->k;
		int z = zone5(r[12]);

		if (r[0] == ENG_LS_SHAPE) {
			L->v = lane_shape(r, ph);
		} else if (r[0] == ENG_LS_FOLLOW) {
			float t = e->fol[z].lvl;

			L->env += (t - L->env) * (t > L->env ? L->ca : L->cr);
			L->v = L->env;
		} else if (r[0] == ENG_LS_RANDOM) { /* rolled every step: the stream never shifts */
			for (int64_t c = step ? k - L->k : 0; c > 0 && c > k - L->k - 8; c--) {
				L->ra = L->rb;
				L->rb = rnd01(&L->rng);
			}
			float s = (float)r[12] * (1.0f / 255.0f);
			float t = s > 0.0f ? clampf((ph - 1.0f + s) / s, 0.0f, 1.0f) : 0.0f;

			/* simplified: smoothstep for the cosine glide (within 1 %), libm-free */
			L->v = L->ra + (L->rb - L->ra) * t * t * (3.0f - 2.0f * t);
		} else {
			if (z ? e->fol[z - 1].trig : step) {
				L->est = 1; /* (re)trigger: the attack from the current value */
			}
			if (L->est == 1) {
				L->env += (1.25f - L->env) * L->ca;
				if (L->env >= 1.0f) {
					L->env = 1.0f;
					L->est = 2;
				}
			} else if (L->est == 2) {
				L->env *= L->cr;
				if (L->env < 1e-4f) {
					L->env = 0.0f;
					L->est = 0;
				}
			}
			L->v = L->env;
		}
		L->k = k;
		if (r[3] == ENG_LB_MACRO) {
			e->lmac[r[4]] += lane_off(L);
		}
	}
}

/* A random mover's value in cycle k: the same whenever the engine runs (no state to keep). */
static float mov_rnd(uint32_t k, int i)
{
	uint32_t x = (k + 0x9E3779B9u * (uint32_t)(i + 1)) * 0x85EBCA6Bu;

	x ^= x >> 13;
	x *= 0xC2B2AE35u;
	return (float)((x ^ x >> 16) >> 8) * (1.0f / 16777216.0f);
}

/* Mover i now, 0 .. 1: its phase is the block count times its step. The square's edges are ramps
 * (4 % of the cycle), the random one glides from one cycle's value to the next.
 */
static float mov_val(const struct eng *e, int i)
{
	const struct eng_mover *m = &e->mv[i];
	uint64_t x = (uint64_t)e->blk * m->inc;
	float ph = (float)((uint32_t)x >> 8) * (1.0f / 16777216.0f);
	uint32_t k = (uint32_t)(x >> 32);

	if (m->shape == ENG_MV_SINE) {
		return 0.5f + 0.5f * fx_sin1(ph);
	}
	if (m->shape == ENG_MV_SAW) {
		return ph;
	}
	if (m->shape == ENG_MV_SQUARE) {
		float edge = ph < 0.5f ? (ph < 0.25f ? ph : 0.5f - ph) : -(ph < 0.75f ? ph - 0.5f : 1.0f - ph);

		return clampf(0.5f + 25.0f * edge, 0.0f, 1.0f);
	}
	float a = mov_rnd(k, i);

	return a + (mov_rnd(k + 1, i) - a) * ph * ph * (3.0f - 2.0f * ph);
}

/* A device of the wash's layer moved by bi (<= 0) of where its fader has it: down from the
 * amount the hand set and back, never above it, however many move it (a fader at its bottom, a
 * device the cap refused: nothing).
 */
static void dev_move(struct eng *e, int target, float bi)
{
	if (target == ENG_MT_SPACE && e->gr.von) {
		e->lk[e->nlk].id = ENG_FX_VERB;
		e->lk[e->nlk].p = 8;
		e->lk[e->nlk++].off = e->fx[ENG_FX_VERB].k[8] * bi;
	}
	for (int p = 0; target == ENG_MT_COLOR && e->gr.con && p < 3; p++) {
		e->lk[e->nlk].id = ENG_FX_COLOR;
		e->lk[e->nlk].p = (int8_t)p;
		e->lk[e->nlk++].off = e->fx[ENG_FX_COLOR].k[p] * bi;
	}
	e->mv_ring += target == ENG_MT_RING ? bi : 0.0f;
}

/* The floor under the movers: the wash's devices are never quite still. Three slow triangles at
 * paces that do not line up, one a device, each moving its amount below where the fader has it
 * and back, in proportion: nothing is brought up, so nothing is asked of the cap. On the engine's blocks,
 * as the movers: a jam's replay drifts as its take did.
 */
#define DRIFT_INC(sec) ((uint32_t)(4294967296.0 * ENG_BLOCK / ((sec) * ENG_RATE)))

static void drift_apply(struct eng *e)
{
	static const struct {
		uint8_t target;
		uint32_t inc;
		float depth; /* of the amount: down by twice this and back */
	} d[3] = {{ENG_MT_SPACE, DRIFT_INC(19.0), 0.10f}, {ENG_MT_COLOR, DRIFT_INC(27.1), 0.08f}, {ENG_MT_RING, DRIFT_INC(41.3), 0.10f}};

	for (int i = 0; i < 3; i++) {
		float ph = (float)((uint32_t)((uint64_t)e->blk * d[i].inc) >> 8) * (1.0f / 16777216.0f);

		dev_move(e, d[i].target, d[i].depth * (ph < 0.5f ? 4.0f * ph - 2.0f : 2.0f - 4.0f * ph));
	}
}

/* A filter mover's DJ filters: one on each slot that reads a bake, for as long as it does (the
 * wash down: let go, no cost). Asked for when the wash's move is over (in a move the stems cost
 * less than they will: a cut voice, the ring out). No room for one: no flash, the mover does not
 * move that slot's filter, and it is tried again each block. One that a lane, a chain or a hand
 * latched meanwhile (eng_inst.by is theirs then) is not the mover's to let go.
 */
static void mov_filters(struct eng *e)
{
	bool any = false, still = !bk_move(e) && !e->bk.dip && !e->gr.wait && !(e->gr.bon && e->gr.lad);

	for (int i = 0; i < ENG_MOVERS; i++) {
		any = any || (e->mv[i].on && e->mv[i].target == ENG_MT_FILTER);
	}
	for (int n = 0; n < ENG_SLOTS && (any || e->mv_dj); n++) {
		struct eng_inst *x = &e->fx[ENG_FX_F1 + n];
		bool want = any && bk_w(e, &e->slot[n]) > 0.0f, there = x->on && x->tgt == n;

		if (e->mv_dj >> n & 1u && !(there && x->by == BY_MOVER)) {
			e->mv_dj &= (uint8_t)~(1u << n); /* a lane, a chain or a hand took it since: theirs */
		}
		if (want && !there && still && latch(e, ENG_FX_F1 + n, n, BY_MOVER, -1)) {
			e->mv_dj |= (uint8_t)(1u << n);
		} else if (!want && e->mv_dj >> n & 1u) {
			x->on = false;
			e->mv_dj &= (uint8_t)~(1u << n);
		}
	}
}

/* The movers on what they move, with the lanes (lv: the slots' level offsets). A stem is moved by
 * the share of its slot that reads a bake (bk_w): nothing with the wash down, in and out with a
 * level move's crossfade. A device is moved down from where its fader has it, and back.
 */
static void movers_apply(struct eng *e, float *lv)
{
	e->mv_ring = 0.0f;
	mov_filters(e);
	if (bk_n(e)) {
		drift_apply(e);
	}
	for (int i = 0; i < ENG_MOVERS; i++) {
		const struct eng_mover *m = &e->mv[i];

		if (!m->on || !bk_n(e)) {
			continue;
		}
		float v = mov_val(e, i), bi = m->amt * (v - 0.5f);

		for (int n = 0; m->target <= ENG_MT_FILTER && n < ENG_SLOTS; n++) {
			struct eng_slot *s = &e->slot[n];
			float w = bk_w(e, s);

			if (m->target == ENG_MT_LEVEL) {
				lv[n] -= 0.5f * m->amt * v * w * s->vol.v; /* (the gain is the square: -12 dB at most) */
			} else if (m->target == ENG_MT_PAN) {
				s->pan = clampf(s->pan + (n & 1 ? -2.0f : 2.0f) * bi * w, -1.0f, 1.0f);
			} else {
				s->dj = clampf(s->dj - 0.8f * m->amt * v * w, -1.0f, 1.0f);
			}
		}
		dev_move(e, m->target, m->amt * (v - 1.0f));
	}
}

/* After the macros: the offsets on their bindings (base = what the fader or macro set). A
 * follower lane on all slots skips its source; an effect param binding idles while its node's
 * instance is not on that slot.
 */
static void lanes_apply(struct eng *e)
{
	float lv[ENG_SLOTS] = {0};

	e->nlk = 0;
	e->lch[0] = e->lch[1] = 0.0f;
	for (int i = 0; i < ENG_LANES; i++) {
		struct eng_lane *L = &e->lane[i];
		const uint8_t *r = L->rec;
		int a = r[4] < ENG_SLOTS ? r[4] : 0, b = r[4] < ENG_SLOTS ? r[4] : ENG_SLOTS - 1;
		int skip = r[0] == ENG_LS_FOLLOW ? zone5(r[12]) : -1;
		float off = lane_off(L);

		if (!L->on || L->idle) {
			continue;
		}
		if (r[3] == ENG_LB_CHORD) { /* the chord sound's level / tone */
			e->lch[r[6] & 1u] += off;
			continue;
		}
		if (r[3] == ENG_LB_NODE && r[4] == ENG_SLOTS) { /* that effect on the master */
			int id = lane_master(r[5]);

			if (id >= 0 && e->fx[id].tgt == ENG_TGT_MASTER && e->fx[id].on &&
			    !(r[5] == 1 && r[6] == 4)) {
				e->lk[e->nlk].id = (int8_t)id;
				e->lk[e->nlk].p = (int8_t)r[6];
				e->lk[e->nlk++].off = off;
			}
			continue;
		}
		for (int n = a; n <= b; n++) {
			struct eng_slot *s = &e->slot[n];

			if (n == skip && r[4] == ENG_SLOTS) {
				continue;
			}
			if (r[3] == ENG_LB_VOL) {
				lv[n] += off;
			} else if (r[3] == ENG_LB_DJ) {
				s->dj = clampf(s->dj + off, -1.0f, 1.0f);
			} else if (r[3] == ENG_LB_PAN) {
				s->pan = clampf(s->pan + off, -1.0f, 1.0f);
			} else if (r[3] == ENG_LB_BLEND) {
				s->blend = clampf(s->blend + off, 0.0f, 1.0f);
			} else if (r[3] == ENG_LB_SEND) {
				const struct eng_inst *x = &e->fx[ENG_FX_VERB];
				float v = clampf(s->send + off, 0.0f, 1.0f);

				if (v > 0.0f && !(x->tgt == ENG_TGT_SEND && x->on) &&
				    !latch(e, ENG_FX_VERB, ENG_TGT_SEND, -1, -1)) {
					L->idle = true; /* the bus idled meanwhile, now refused */
					nack(e, ENG_NK_BUSY);
					break;
				}
				s->send = v;
			} else if (r[3] == ENG_LB_NODE) {
				int id = s->ninst[r[5]];

				if (id >= 0 && e->fx[id].tgt == n && e->fx[id].on &&
				    !(inst_type(id) == NT_FILTER && r[6] == 4)) { /* a mode never moves */
					e->lk[e->nlk].id = (int8_t)id;
					e->lk[e->nlk].p = (int8_t)r[6];
					e->lk[e->nlk++].off = off;
				}
			}
		}
	}
	movers_apply(e, lv);
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (lv[n] != e->slot[n].lvol.tgt) {
			ramp_to(&e->slot[n].lvol, lv[n], ENG_BLOCK);
		}
	}
}

/* Instance id's knob p as the lanes move it this block. */
static float knob(const struct eng *e, int id, int p)
{
	float v = e->fx[id].k[p];

	for (int i = 0; i < e->nlk; i++) {
		v = e->lk[i].id == id && e->lk[i].p == p ? clampf(v + e->lk[i].off, 0.0f, 1.0f) : v;
	}
	return v;
}

/* ---- the draw context: Function tap, then hold ---- */

/* The selected lane's points become the faders' values, each held until its fader moves. */
static void draw_points(struct eng *e)
{
	const uint8_t *r = e->lane[e->draw.sel].rec;

	for (int n = 0; n < 4; n++) {
		e->draw.p[n] = (struct eng_ramp){.v = (float)r[7 + n] / 255.0f, .tgt = (float)r[7 + n] / 255.0f};
		e->draw.pw[n] = true;
		e->draw.pg[n] = false;
		e->draw.pref[n] = e->fpos[n];
	}
}

static void draw_edit(struct eng *e)
{
	e->draw.edit = true;
	e->draw.drawn |= (uint8_t)(1u << e->draw.sel);
}

static void draw_enter(struct eng *e)
{
	e->draw.on = true;
	e->draw.at = e->blk;
	e->draw.edit = false;
	e->draw.flash = e->blk + ENG_MS(320);
	e->fn_touched = true; /* entry disarms power-off */
	draw_points(e);
}

static void draw_leave(struct eng *e)
{
	e->draw.on = false;
	if (e->draw.edit) {
		e->draw.seq++; /* release keeps the shape; the app saves it */
	}
}

/* A key pressed in draw: Track n selects lane n, the rocker steps the rate. */
static void draw_key(struct eng *e, int k)
{
	uint8_t *r = e->lane[e->draw.sel].rec;

	if (k <= ENG_T4) {
		e->draw.sel = (uint8_t)k;
		e->draw.flash = e->blk + ENG_MS(320);
		draw_points(e);
	} else if (k == ENG_RWD || k == ENG_FWD) {
		int i = (r[1] & 7) + (k == ENG_FWD ? 1 : -1); /* rwd slower, fwd faster */

		if (i >= 0 && i <= 7) {
			r[1] = (uint8_t)((r[1] & ~7u) | (unsigned)i);
			draw_edit(e);
		}
	}
}

/* vol+ in draw: 3+ taps set the master BPM (the mean of the last 4 intervals, 2 s timeout),
 * over the lead's; it glides there on the next beat.
 * Simplified: the BPM only; the last tap setting the beat phase waits for live input (Phase 9).
 */
static void tap_tempo(struct eng *e, uint32_t raw)
{
	uint32_t *t = e->draw.tap;

	if (e->ck.on) {
		nack(e, ENG_NK_STATE); /* a MIDI clock holds the master */
		return;
	}
	if (e->draw.ntap && raw - t[e->draw.ntap - 1] > ENG_MS(2000)) {
		e->draw.ntap = 0;
	}
	if (e->draw.ntap == 5) {
		memmove(t, t + 1, 4 * sizeof(*t));
		e->draw.ntap = 4;
	}
	t[e->draw.ntap++] = raw;
	e->draw.tap_flash = e->blk + ENG_MS(80);
	if (e->draw.ntap < 3 || raw == t[0]) {
		return;
	}
	uint64_t bpm = (uint64_t)30000u * 65536u * (e->draw.ntap - 1u) / (raw - t[0]);

	bpm = bpm < 40u << 16 ? 40u << 16 : bpm > 300u << 16 ? 300u << 16 : bpm;
	e->tap_bpm = (uint32_t)bpm;
	e->spd_i = 0; /* a tapped tempo is the tempo: the song speed's step ends, its tracks with it */
	e->spd_turn = true;
	if (e->playing && e->started && e->bpm) {
		grid_rebase(e);
		e->bpm_tgt = e->tap_bpm;
		e->bpm_steps = 1;
	} else {
		e->bpm = e->tap_bpm;
		e->bpm_steps = 0;
		spd_land(e);
		retempo(e);
	}
}

/* Per block in draw: the points follow their faders. */
static void draw_step(struct eng *e)
{
	uint8_t *r = e->lane[e->draw.sel].rec;

	for (int n = 0; e->draw.on && n < 4; n++) {
		ramp_adv(&e->draw.p[n], ENG_BLOCK);
		uint8_t v = (uint8_t)(e->draw.p[n].v * 255.0f + 0.5f);

		if (!e->draw.pw[n] && v != r[7 + n]) {
			r[7 + n] = v;
			draw_edit(e);
		}
	}
}

/* Before a block: macros, chains, engage fades, knob glides, chance, the DSP settings; which
 * slots render apart.
 */
static void fx_control(struct eng *e)
{
	struct eng_inst *sp = &e->fx[ENG_FX_VERB], *br = &e->fx[ENG_FX_BREP];

	draw_step(e);
	lanes_step(e);
	gr_step(e);
	for (int n = 0; n < ENG_SLOTS; n++) {
		mac_step(e, n);
		chain_step(e, n);
		if (e->slot[n].stolen && !e->slot[n].cut) {
			uncut(e, n);
		}
	}
	lanes_apply(e);
	if (sp->tgt == ENG_TGT_SEND && sp->on) { /* the send bus echo-verb idles once silent */
		bool feed = false;

		for (int n = 0; n < ENG_SLOTS; n++) {
			feed |= e->slot[n].send > 0.0f || e->slot[n].sendv > 0.0f;
		}
		e->bus_quiet = feed || e->verb.peak >= 1.0f ? 0 : (uint8_t)(e->bus_quiet + 1);
		sp->on = e->bus_quiet < 50;
	}
	chance(e);
	if (!br->on && e->brp.slot >= 0) {
		br_end(e);
	}
	e->fxs = 0;
	e->dkey = -1;
	for (int id = 0; id < ENG_FX_N; id++) {
		struct eng_inst *x = &e->fx[id];

		if (x->tgt < 0) {
			continue;
		}
		if (!x->on && !x->egn) { /* faded out: bypassed */
			x->tgt = x->by = -1;
			x->kleft = 0;
			x->guard = false;
			continue;
		}
		x->egn = x->on ? (uint8_t)(x->egn < 10 ? x->egn + 1 : 10) : (uint8_t)(x->egn - 1);
		if (x->kleft) { /* a chain reload's params, a beat long */
			for (int i = 0; i < ENG_KNOBS; i++) {
				x->k[i] += (x->kt[i] - x->k[i]) / (float)x->kleft;
			}
			x->kleft--;
		}
		fx_set(e, id);
		if (x->tgt < ENG_SLOTS && !x->quiet) {
			e->fxs |= (uint8_t)(1u << x->tgt);
		}
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		if (s->send > 0.0f || s->sendv > 0.0f || split_on(s) || s->pan != 0.0f || s->pnl != 0.0f ||
		    s->pnr != 0.0f) {
			e->fxs |= (uint8_t)(1u << n);
		}
	}
	if (e->fx[ENG_FX_GRAIN].tgt >= 0 && e->gcap >= 1 && e->gcap <= 4) {
		e->fxs |= (uint8_t)(1u << (e->gcap - 1)); /* the source slot apart: its signal is read */
	}
	bool bus = bk_bus(e);

	e->bk.dir = 0;
	for (int n = 0; n < ENG_SLOTS; n++) { /* a washed stem's slot goes to the wash's bus */
		float w = bus ? bk_w(e, &e->slot[n]) : 0.0f;

		if (w == 1.0f && e->bk.bw[n] == 1.0f && !(e->fxs >> n & 1u)) {
			e->bk.dir |= (uint8_t)(1u << n); /* all of it, and nothing of its own on it: straight there */
		} else if (e->bk.bw[n] > 0.0f || w > 0.0f) {
			e->fxs |= (uint8_t)(1u << n); /* apart: its chain first, or a share of it only */
		}
	}
	if (e->fx[ENG_FX_DUCK].tgt >= 0 && e->duck.mode < 0.5f) {
		int z = (int)(e->duck.key * 4.0f);

		e->dkey = (int8_t)(z > 3 ? 3 : z);
	}
}

/* After the voices: each slot's chain (nodes before the split, the split, the nodes after it
 * on the dirty path, the blend sum; a structural fade against the slot's input), then what it
 * holds outside the chain in the fixed order, its send tap, the slot into the mix; the send
 * bus; the master chain.
 */
/* sin(t x pi / 2), 0 <= t <= 1, within 2e-4 (Taylor to t^7, libm-free) */
static float sin_q(float t)
{
	float t2 = t * t;

	return t * (1.5707963f + t2 * (-0.6459641f + t2 * (0.0796926f - t2 * 0.0046818f)));
}

/* Pan, constant power (-3 dB at the center, normalized to 1 there): a mono stem pans as a point
 * (+3 dB at either end), a stereo one as a balance (the far side down, the near one at 1). The
 * gains ramp over the block from the last block's.
 */
static void pan_run(const struct eng *e, struct eng_slot *s, float *l, float *r, int nb)
{
	float x = (s->pan + 1.0f) * 0.5f, gl = 1.4142136f * sin_q(1.0f - x), gr = 1.4142136f * sin_q(x);

	if (!(s->va >= 0 && e->voice[s->va].mono)) {
		gl = gl < 1.0f ? gl : 1.0f;
		gr = gr < 1.0f ? gr : 1.0f;
	}
	gl -= 1.0f;
	gr -= 1.0f;
	float al = s->pnl, ar = s->pnr, dl = (gl - al) * INV_NB(e), dr = (gr - ar) * INV_NB(e);

	for (int i = 0; i < nb; i++) {
		al += dl;
		ar += dr;
		l[i] += al * l[i];
		r[i] += ar * r[i];
	}
	s->pnl = s->pan != 0.0f ? gl : 0.0f; /* center: exactly 0, so the stage turns off */
	s->pnr = s->pan != 0.0f ? gr : 0.0f;
}

static void fx_post(struct eng *e, float *L, float *R)
{
	static const uint8_t fixed[] = {ENG_FX_DUCK, ENG_FX_FM, ENG_FX_WAH, ENG_FX_COLOR,
					ENG_FX_COLOR2, ENG_FX_SHIFT, ENG_FX_SHIFT2, ENG_FX_GRAIN,
					ENG_FX_VERB};
	int gt = e->fx[ENG_FX_GRAIN].tgt, nb = ENG_BLOCK >> e->hs;
	int src = e->gcap == 5 ? -1 : e->gcap ? e->gcap - 1 : gt < ENG_SLOTS ? gt : -1;
	bool bus = bk_bus(e), any = e->bk.dir != 0;

	/* the window is written (live, or a fill started by an action this block) unless its source
	 * slot is cut: writing silence is never useful
	 */
	e->gwr = gt >= 0 && (!e->grain.frozen || e->grain.fill) &&
		 (src < 0 || e->slot[src].mute.tgt > 0.0f);
	if (e->gwr && e->gcap >= 1 && e->gcap <= 4) { /* a slot's signal, before any chain runs */
		fx_grain_write(&e->grain, e->sl[e->gcap - 1][0], e->sl[e->gcap - 1][1], nb);
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		TAP(ENG_TAP_F0 + n, L, R, 0, nb);
		struct eng_slot *s = &e->slot[n];
		float *l = e->sl[n][0], *r = e->sl[n][1];
		unsigned done = 1u << ENG_FX_BREP;
		bool spl = split_on(s), fd = s->fg0 < 1.0f || s->fg1 < 1.0f;

		if (!(e->fxs >> n & 1u)) {
			continue;
		}
		if (e->fx[ENG_FX_BREP].tgt == n) {
			fx_run(e, ENG_FX_BREP, l, r);
		}
		if (fd) {
			memcpy(e->rs[0], l, sizeof(e->rs[0]));
			memcpy(e->rs[1], r, sizeof(e->rs[1]));
		}
		for (int k = 0; k <= 4; k++) {
			if (k == s->split && spl) {
				fx_split_pre(&s->sp, l, r, e->cc[0] + FX_ALIGN, e->cc[1] + FX_ALIGN, s->blendv,
					     s->blend, nb);
			}
			int id = k < 4 ? s->ninst[k] : -1;

			if (id >= 0 && e->fx[id].tgt == n && !(done >> id & 1u)) {
				fx_run(e, id, l, r);
				done |= 1u << id;
			}
		}
		if (spl) {
			fx_split_post(&s->sp, l, r, e->cc[0] + FX_ALIGN, e->cc[1] + FX_ALIGN, s->blendv,
				      s->blend, nb);
		}
		s->blendv = s->blend;
		for (int k = 0; k < 1 + (int)sizeof(fixed); k++) {
			int id = k == 0 ? ENG_FX_F1 + n : fixed[k - 1];

			if (e->fx[id].tgt == n && !(done >> id & 1u)) {
				fx_run(e, id, l, r);
				done |= 1u << id;
			}
		}
		if (fd) { /* a structural change: all of it fades against the slot's input */
			float g = s->fg0, dg = (s->fg1 - s->fg0) * INV_NB(e);

			for (int i = 0; i < nb; i++) {
				g += dg;
				l[i] = e->rs[0][i] + g * (l[i] - e->rs[0][i]);
				r[i] = e->rs[1][i] + g * (r[i] - e->rs[1][i]);
			}
			s->fg0 = s->fg1 = 1.0f;
		}
		if (s->pan != 0.0f || s->pnl != 0.0f || s->pnr != 0.0f) {
			pan_run(e, s, l, r, nb);
		}
		if (s->send > 0.0f || s->sendv > 0.0f) { /* post-fader send, ramped per block */
			float g = s->sendv, dg = (s->send - s->sendv) * INV_NB(e);

			for (int i = 0; i < nb; i++) {
				g += dg;
				e->sb[0][i] += g * l[i];
				e->sb[1][i] += g * r[i];
			}
			s->sendv = s->send;
		}
		float w0 = e->bk.bw[n], w1 = bus ? bk_w(e, s) : 0.0f;

		e->bk.bw[n] = w1;
		if (w0 > 0.0f || w1 > 0.0f) { /* its share on the wash's bus, ramped over the block */
			float dw = (w1 - w0) * INV_NB(e);

			for (int i = 0; i < nb; i++) {
				float a, b;

				w0 += dw;
				a = w0 * l[i];
				b = w0 * r[i];
				e->cy[0][i] += a;
				e->cy[1][i] += b;
				L[i] += l[i] - a;
				R[i] += r[i] - b;
			}
			any = true;
			continue;
		}
		for (int i = 0; i < nb; i++) {
			L[i] += l[i];
			R[i] += r[i];
		}
	}
	bk_mix(e, L, R, any);
	TAP(ENG_TAP_SEND, L, R, 0, nb);
	ST(ENG_ST_SLOTS);
	if (e->fx[ENG_FX_VERB].tgt == ENG_TGT_SEND) { /* the return, wet only */
		fx_run(e, ENG_FX_VERB, e->sb[0], e->sb[1]);
		for (int i = 0; i < nb; i++) {
			L[i] += e->sb[0][i];
			R[i] += e->sb[1][i];
		}
	}
	TAP(ENG_TAP_PRE, L, R, 0, nb);
	ST(ENG_ST_SEND);
	if (e->gwr && e->gcap == 5) { /* the master sum before the master chain: read from next block */
		fx_grain_write(&e->grain, L, R, nb);
	}
	ST(ENG_ST_GWRITE);
	if (gt == ENG_TGT_MASTER) { /* granular first: the rest of the master chain plays the grains */
		fx_run(e, ENG_FX_GRAIN, L, R);
	}
	for (size_t k = 0; k < sizeof(fixed); k++) {
		if (e->fx[fixed[k]].tgt == ENG_TGT_MASTER && fixed[k] != ENG_FX_GRAIN && !bk_own(e, fixed[k])) {
			fx_run(e, fixed[k], L, R);
		}
	}
}

/* ---- render ---- */

static inline __attribute__((always_inline)) void mix_voice(struct eng *e, int n, float g,
							    float *l, float *r, bool run,
							    uint64_t inc)
{
	struct eng_voice *v = &e->voice[n];
	float gg = g * v->trim * v->uf;

	if (v->br) {
		gg *= br_gain(e, v);
	}
	if (gg != 0.0f && v->frac == 0) { /* on a source frame (1.0x): exact, cheap */
		*l += gg * v->h[1][0];
		*r += gg * v->h[1][1];
	} else if (gg != 0.0f) {
		float t = (float)v->frac * (1.0f / 4294967296.0f);

		*l += gg * hermite(v->h[0][0], v->h[1][0], v->h[2][0], v->h[3][0], t);
		*r += gg * hermite(v->h[0][1], v->h[1][1], v->h[2][1], v->h[3][1], t);
	}
	v->uf = clampf(v->uf + v->ufd, 0.0f, 1.0f);
	if (run) {
		advance(e, n, inc);
	}
}

/* The bounds of a voice's fast run (voice_seg): ipos may step to [lo, hi] while every frame
 * it fetches is in the decoded block and the song, with no loop wrap. false: no fast run.
 */
static bool fast_bounds(const struct eng *e, int n, int64_t *lo, int64_t *hi)
{
	const struct eng_voice *v = &e->voice[n];
	const struct eng_tl *t = &e->tl[v->tl];
	bool wrap = e->loop_on && t->lp && aligned(e, n);

	if (v->br || v->under || v->dec_id < 0 || !v->frames) {
		return false;
	}
	int64_t f0 = dec_f0(v), top = f0 + dec_len(v) - 1; /* the decoded part */
	top = top < (int64_t)v->frames - 1 ? top : (int64_t)v->frames - 1;
	if (v->dir > 0) { /* fetches ipos + 2 */
		*lo = v->ipos;
		*hi = top - 2;
		if (wrap && *hi > t->lz - 1) {
			*hi = t->lz - 1;
		}
		/* (before the block: a slot that ran reversed past the song's start and was turned
		 * forward there plays silence the general way, the decoded block is not its place)
		 */
		return *hi >= v->ipos && v->ipos + 3 >= f0;
	}
	if (wrap || v->ipos - 3 > top) { /* fetches ipos - 2 */
		return false;
	}
	*lo = f0 + 2;
	if (rev_on(v) && *lo <= v->ra) {
		*lo = v->ra + 1; /* (at its loop's start it jumps: the general way) */
	}
	*hi = v->ipos;
	return *lo <= v->ipos;
}

/* A voice wholly outside its song (past its end, before its start: every frame it reads is
 * silence) over up to n samples: how many of them it stays so, with no loop's jump among them.
 * Those are run in one go (voice_seg): the place moves on, nothing is fetched or summed.
 */
static int quiet_run(const struct eng *e, int vn, uint64_t inc, int n)
{
	const struct eng_voice *v = &e->voice[vn];
	const struct eng_tl *t = &e->tl[v->tl];
	int64_t k; /* the steps it may take */

	if (v->br || v->under) {
		return 0;
	}
	if (v->dir > 0) { /* reads ipos - 1 .. ipos + 2 */
		if (v->ipos > (int64_t)v->frames) {
			k = e->loop_on && t->lp && aligned(e, vn) ? t->lz - 1 - v->ipos : INT32_MAX;
		} else {
			k = -3 - v->ipos;
		}
	} else { /* reads ipos + 1 .. ipos - 2 */
		k = v->ipos < -1 ? INT32_MAX : v->ipos - 2 - (int64_t)v->frames;
		if (rev_on(v) && k > v->ipos - v->ra - 1) {
			k = v->ipos - v->ra - 1;
		}
	}
	if (k < 0) {
		return 0;
	}
	k = k < (1 << 20) ? k : 1 << 20;
	uint64_t m = inc ? ((((uint64_t)k + 1) << 32) - 1 - v->frac) / inc : (uint64_t)n;

	return m < (uint64_t)n ? (int)m : n;
}

/* One voice over a segment: gain g[i], x eqp(1 - x[i]) (xs 1) or eqp(x[i]) (xs 2) in a
 * crossfade, into l / r. Voices only share e->brp (one beat repeat) and counters, so a voice
 * runs its whole segment at once; the sums into a buffer keep the per-sample order. Inside
 * the decoded block it runs on locals (fast run), exactly as mix_voice + advance would.
 */
static inline __attribute__((always_inline)) void flat_run(const int16_t *z, int dz, float gg,
							   float *l, float *r, int n)
{
	for (int k = 0; gg != 0.0f && k < n; k++, z += dz) {
		l[k] += gg * (float)z[0];
		r[k] += gg * (float)z[1];
	}
}

/* flat: no crossfade and g[] holds one value over the segment (the faders and the transport
 * rest): the steady runs take the gain once.
 */
static void voice_seg(struct eng *e, int vn, int s0, int s1, const float *g, const float *x,
		      int xs, float *l, float *r, bool run, uint64_t inc, bool flat)
{
	struct eng_voice *v = &e->voice[vn];
	int i = s0;

	if (v->stale) { /* sounds again: the history at ipos, as a rendered voice would have it */
		v->stale = false;
		if (!v->under) {
			(void)reprime(e, v, v->ipos, v->frac);
		}
	}
	bool pre = run && v->dir > 0 && !v->br && !v->under && v->dec_id >= 0 && v->frames;

	if (pre) {
		/* the segment's frames decoded before it runs (to the stored block's end at most):
		 * one fast run, not one to the decoded edge, a sample the general way and another;
		 * past the stored block's end a fetch decodes what is left of the segment
		 */
		uint64_t acc = (uint64_t)v->frac + inc * (uint64_t)(s1 - s0);
		int64_t k = ((v->ipos + 2 + (int64_t)(acc >> 32) - dec_f0(v)) >> v->sh) + 1;

		k = k < ENG_FPB ? k : ENG_FPB;
		if (k > v->ds.k) {
			int k0 = v->ds.k;

			ST_IN();
			(v->mono ? adpcm_dec_run1 : adpcm_dec_run)(&v->ds, v->blk[v->dsl], v->dec, (int)k);
			ST_OUT(ENG_ST_DEC);
			PROF_DEC(v->ds.k - k0);
		}
	}
	while (i < s1) {
		int64_t lo, hi;
		int qn = run ? quiet_run(e, vn, inc, s1 - i) : 0;

		if (qn) { /* outside its song: silence, the place moves on */
			uint64_t acc = (uint64_t)v->frac + inc * (uint64_t)qn;

			v->frac = (uint32_t)acc;
			v->ipos += (int64_t)(acc >> 32) * v->dir;
			memset(v->h, 0, sizeof(v->h));
			for (int k = 0; v->ufd != 0.0f && k < qn; k++) {
				v->uf = clampf(v->uf + v->ufd, 0.0f, 1.0f);
			}
			i += qn;
			continue;
		}
		if (run && fast_bounds(e, vn, &lo, &hi)) {
			float h0l = v->h[0][0], h0r = v->h[0][1], h1l = v->h[1][0], h1r = v->h[1][1];
			float h2l = v->h[2][0], h2r = v->h[2][1], h3l = v->h[3][0], h3r = v->h[3][1];
			float uf = v->uf, ufd = v->ufd, trim = v->trim;
			uint32_t frac = v->frac;
			int64_t ipos = v->ipos, f0 = dec_f0(v);
			int dir = v->dir, sh = v->sh;
			const int16_t *dec = v->dec;
			/* an integer step on a source frame: 1.0x, or 1.0x at 24 kHz (2 frames a sample) */
			bool istep = (uint32_t)inc == 0 && frac == 0 && (inc >> 32) - 1u < 2u;

			if (istep) {
				/* sample j plays frame ipos + j st dir, the history h1, h2, h3 and then the
				 * block; no Hermite, one fetch per sample (lo-fi: stored frame (ipos +
				 * j st dir) >> sh, each held 2^sh frames)
				 */
				int st = (int)(inc >> 32);
				int64_t room = (dir > 0 ? hi - ipos : ipos - lo) >> (st - 1); /* st is 1 or 2 */
				int m = (int64_t)(s1 - i) < room ? s1 - i : (int)room, j = 0;
				const float fl[3] = {h1l, h2l, h3l}, fr[3] = {h1r, h2r, h3r};
				int dq = 2 * st * dir;
				int64_t kq = ipos - f0 + (int64_t)(st == 1 ? 3 : 4) * dir; /* sample j0's frame */
				const int16_t *q = sh ? dec : dec + 2 * kq;

				for (; j < m && j * st < 3; j++, i++) {
					float gi = xs == 0 ? g[i] : g[i] * eqp(xs == 1 ? 1.0f - x[i] : x[i]);
					float gg = gi * trim * uf;

					if (gg != 0.0f) {
						l[i] += gg * fl[j * st];
						r[i] += gg * fr[j * st];
					}
					uf = clampf(uf + ufd, 0.0f, 1.0f);
				}
				if (sh) {
					int j0 = st == 1 ? 3 : 2;

					kq += (int64_t)(j - j0) * st * dir;
					if (xs == 0 && (ufd == 0.0f || (uf >= 1.0f && ufd > 0.0f))) {
						/* steady: uf holds; the frame's place in the block fits 32 bits */
						int kk = (int)kq, dk = st * dir;

						if (flat && j < m && st == 1 << sh) { /* a stored frame a sample */
							flat_run(dec + 2 * (kk >> sh), 2 * dir, g[i] * trim * uf, &l[i],
								 &r[i], m - j);
							i += m - j;
							j = m;
						}
						for (; j < m; j++, i++, kk += dk) {
							float gg = g[i] * trim * uf;
							const int16_t *z = dec + 2 * (kk >> sh);

							if (gg != 0.0f) {
								l[i] += gg * (float)z[0];
								r[i] += gg * (float)z[1];
							}
						}
					}
					for (; j < m; j++, i++, kq += st * dir) {
						float gi = xs == 0 ? g[i] : g[i] * eqp(xs == 1 ? 1.0f - x[i] : x[i]);
						float gg = gi * trim * uf;
						const int16_t *z = dec + 2 * (kq >> sh);

						if (gg != 0.0f) {
							l[i] += gg * (float)z[0];
							r[i] += gg * (float)z[1];
						}
						uf = clampf(uf + ufd, 0.0f, 1.0f);
					}
				}
				if (xs == 0 && (ufd == 0.0f || (uf >= 1.0f && ufd > 0.0f))) {
					if (flat && j < m) {
						flat_run(q, dq, g[i] * trim * uf, &l[i], &r[i], m - j);
						i += m - j;
						j = m;
					}
					for (; j < m; j++, i++, q += dq) { /* steady: uf holds */
						float gg = g[i] * trim * uf;

						if (gg != 0.0f) {
							l[i] += gg * (float)q[0];
							r[i] += gg * (float)q[1];
						}
					}
				}
				for (; j < m; j++, i++, q += dq) {
					float gi = xs == 0 ? g[i] : g[i] * eqp(xs == 1 ? 1.0f - x[i] : x[i]);
					float gg = gi * trim * uf;

					if (gg != 0.0f) {
						l[i] += gg * (float)q[0];
						r[i] += gg * (float)q[1];
					}
					uf = clampf(uf + ufd, 0.0f, 1.0f);
				}
				/* the history after m steps: frames ipos + (k - 1) dir, k = 0..3 */
				ipos += (int64_t)m * st * dir;
				float hl[4], hr[4];
				int bq = (int)(ipos - f0); /* in the block: fits */

				for (int k = 0; k < 4; k++) {
					int d = m * st + k - 1; /* frames past the old h1 */

					if (d <= 2) {
						hl[k] = d < 0 ? h0l : d == 0 ? h1l : d == 1 ? h2l : h3l;
						hr[k] = d < 0 ? h0r : d == 0 ? h1r : d == 1 ? h2r : h3r;
					} else {
						const int16_t *z = dec + 2 * ((bq + (k - 1) * dir) >> sh);

						hl[k] = (float)z[0];
						hr[k] = (float)z[1];
					}
				}
				h0l = hl[0];
				h0r = hr[0];
				h1l = hl[1];
				h1r = hr[1];
				h2l = hl[2];
				h2r = hr[2];
				h3l = hl[3];
				h3r = hr[3];
			}
			if (i < s1 && !istep) {
				/* resampling: Hermite between source frames, 0..n fetches a sample (lo-fi:
				 * every frame steps, a stored frame held 2^sh of them)
				 */
				int room = (int)(dir > 0 ? hi - ipos : ipos - lo), used = 0, dq = 2 * dir;
				int64_t kq = ipos + 2 * dir - f0; /* h3's frame in the block */
				const int16_t *q = dec + 2 * (kq >> sh), *z = NULL;
				int kk = (int)kq; /* (in the block: fits) */
				float zl = 0.0f, zr = 0.0f; /* the stored frame at z, read last */
				bool ufs = ufd == 0.0f || (uf >= 1.0f && ufd > 0.0f); /* uf holds */

/* the frame n steps on, into a and b */
#define HELD(a, b, n) \
	do { \
		const int16_t *p_ = dec + 2 * ((kk + (n) * dir) >> sh); \
		if (p_ != z) { \
			z = p_; \
			zl = (float)z[0]; \
			zr = (float)z[1]; \
		} \
		a = zl; \
		b = zr; \
	} while (0)

				for (; i < s1; i++) {
					uint64_t acc = (uint64_t)frac + inc;
					int steps = (int)(acc >> 32);

					if (used + steps > room) {
						break;
					}
					float gi = xs == 0 ? g[i] : g[i] * eqp(xs == 1 ? 1.0f - x[i] : x[i]);
					float gg = gi * trim * uf;

					if (gg != 0.0f && frac == 0) {
						l[i] += gg * h1l;
						r[i] += gg * h1r;
					} else if (gg != 0.0f) {
						float t = (float)frac * (1.0f / 4294967296.0f);

						l[i] += gg * hermite(h0l, h1l, h2l, h3l, t);
						r[i] += gg * hermite(h0r, h1r, h2r, h3r, t);
					}
					if (!ufs) {
						uf = clampf(uf + ufd, 0.0f, 1.0f);
					}
					frac = (uint32_t)acc;
					used += steps;
					if (sh && steps) {
						/* lo-fi: the history after all the steps in one go, a stored frame
						 * read once however many of them it is held for
						 */
						switch (steps) {
						case 1:
							h0l = h1l;
							h0r = h1r;
							h1l = h2l;
							h1r = h2r;
							h2l = h3l;
							h2r = h3r;
							HELD(h3l, h3r, 1);
							break;
						case 2:
							h0l = h2l;
							h0r = h2r;
							h1l = h3l;
							h1r = h3r;
							HELD(h2l, h2r, 1);
							HELD(h3l, h3r, 2);
							break;
						case 3:
							h0l = h3l;
							h0r = h3r;
							HELD(h1l, h1r, 1);
							HELD(h2l, h2r, 2);
							HELD(h3l, h3r, 3);
							break;
						default:
							HELD(h0l, h0r, steps - 3);
							HELD(h1l, h1r, steps - 2);
							HELD(h2l, h2r, steps - 1);
							HELD(h3l, h3r, steps);
							break;
						}
						kk += steps * dir;
					}
					while (!sh && steps--) {
						q += dq;
						h0l = h1l;
						h0r = h1r;
						h1l = h2l;
						h1r = h2r;
						h2l = h3l;
						h2r = h3r;
						h3l = (float)q[0];
						h3r = (float)q[1];
					}
				}
				ipos += (int64_t)used * dir;
#undef HELD
			}
			v->h[0][0] = h0l;
			v->h[0][1] = h0r;
			v->h[1][0] = h1l;
			v->h[1][1] = h1r;
			v->h[2][0] = h2l;
			v->h[2][1] = h2r;
			v->h[3][0] = h3l;
			v->h[3][1] = h3r;
			v->uf = uf;
			v->frac = frac;
			v->ipos = ipos;
			if (i == s1) {
				break;
			}
		}
		if (!run && !v->br) { /* stopped: no advance, the voice holds its position */
			float uf = v->uf;

			for (; i < s1; i++) {
				float gi = xs == 0 ? g[i] : g[i] * eqp(xs == 1 ? 1.0f - x[i] : x[i]);
				float gg = gi * v->trim * uf;

				if (gg != 0.0f && v->frac == 0) {
					l[i] += gg * v->h[1][0];
					r[i] += gg * v->h[1][1];
				} else if (gg != 0.0f) {
					float t = (float)v->frac * (1.0f / 4294967296.0f);

					l[i] += gg * hermite(v->h[0][0], v->h[1][0], v->h[2][0], v->h[3][0], t);
					r[i] += gg * hermite(v->h[0][1], v->h[1][1], v->h[2][1], v->h[3][1], t);
				}
				uf = clampf(uf + v->ufd, 0.0f, 1.0f);
			}
			v->uf = uf;
			break;
		}
		/* one sample the general way: a block edge, a wrap, a repeat, an underrun */
		PROF_GEN();
		e->seg_i = i;
		e->seg_ah = pre ? 1 + (int)((inc * (uint64_t)(s1 - i - 1) + 0xFFFFFFFFu) >> 32) : 0;
		mix_voice(e, vn, xs == 0 ? g[i] : g[i] * eqp(xs == 1 ? 1.0f - x[i] : x[i]), &l[i],
			  &r[i], run, inc);
		e->seg_ah = 0;
		i++;
	}
}

/* A silent voice (its slot cut, the mute ramp done: every gain 0) over n samples: no output,
 * only the position runs on (the carries of n increments, the loop wrap of an aligned voice),
 * so the read path stays right; h is filled again when it sounds (bit-exact). Not for a beat
 * repeat, an underrun or a fading voice (their state moves per sample).
 */
static bool voice_skip(struct eng *e, int vn, int n, bool run, uint64_t inc)
{
	struct eng_voice *v = &e->voice[vn];
	const struct eng_tl *t = &e->tl[v->tl];

	if (v->br || v->under || !(v->ufd == 0.0f || (v->uf >= 1.0f && v->ufd > 0.0f))) {
		return false;
	}
	v->stale = true;
	if (!run) {
		return true;
	}
	uint64_t acc = (uint64_t)v->frac + inc * (uint64_t)n;

	v->frac = (uint32_t)acc;
	v->ipos += (int64_t)(acc >> 32) * v->dir;
	while (e->loop_on && t->lp && aligned(e, vn) && v->ipos >= t->lz) {
		v->ipos -= t->lz - t->la;
	}
	while (v->ipos <= v->ra && rev_on(v)) {
		rev_wrap(v);
	}
	return true;
}

/* A follower's peak, before slot gain and inserts: the source frames voice vn played since p0
 * (its decoded block's part), every 4th, x its trim.
 * Simplified: 1 frame in 4 and the stems' own peaks (no crossfade law): a few % of the cost of a
 * pre-gain render pass; a hi-hat's peak may read low (Q27's test set says if that matters).
 */
static void fol_scan(struct eng *e, int n, int vn, int64_t p0)
{
	const struct eng_voice *v = vn >= 0 ? &e->voice[vn] : NULL;
	int64_t f0, a, b;
	int pk = 0;

	if (!v || v->tl < 0 || v->dec_id < 0) {
		return;
	}
	f0 = dec_f0(v);
	a = p0 < v->ipos ? p0 : v->ipos;
	b = p0 < v->ipos ? v->ipos : p0;
	a = a > f0 ? a : f0;
	b = b < f0 + dec_len(v) ? b : f0 + dec_len(v);
	for (int64_t f = a; f < b; f += 4) {
		int64_t k = (f - f0) >> v->sh;
		int l = v->dec[2 * k], r = v->dec[2 * k + 1];

		l = l < 0 ? -l : l;
		r = r < 0 ? -r : r;
		l = l > r ? l : r;
		pk = l > pk ? l : pk;
	}
	float p = (float)pk * v->trim;

	e->fol[n].pk = p > e->fol[n].pk ? p : e->fol[n].pk;
}

static const float live_one[ENG_BLOCK] = {[0 ... ENG_BLOCK - 1] = 1.0f};

/* The running timelines (e->act[0 .. nact), their steps in e->tinc) over [s0, s1). */
static void tl_adv(struct eng *e, int nact, int s0, int s1)
{
	for (int k = 0; k < nact; k++) { /* after the voices, as each sample had it */
		struct eng_tl *t = &e->tl[e->act[k]];
		uint64_t inc = e->tinc[e->act[k]];

		int i0 = s0, hs = e->hs;

		if (e->playing && e->M + ((int64_t)s0 << hs) < t->run_at) { /* starts later in the segment */
			int64_t d = (t->run_at - e->M + (1 << hs) - 1) >> hs; /* its first sample */

			i0 = d < s1 ? (int)d : s1;
		}
		for (int i = i0; i < s1; i++) {
			uint64_t acc = (uint64_t)t->sfrac + inc;

			t->sfrac = (uint32_t)acc;
			t->S += (int64_t)(acc >> 32);
			if (e->loop_on && t->lp && t->S >= t->lz) {
				t->S -= t->lz - t->la;
			}
		}
	}
}

/* The running timelines over [s0, s1) with no audio: a tape brake renders the mix in its own
 * time (brk.src), while the clock and the timelines keep real time here.
 */
static void tl_run(struct eng *e, int s0, int s1)
{
	int nact = 0;

	for (int j = 0; j < ENG_SONGS; j++) {
		if (e->tl[j].used && e->tl[j].run) {
			e->tinc[j] = tl_inc(e, &e->tl[j]) << e->hs;
			e->act[nact++] = (uint8_t)j;
		}
	}
	tl_adv(e, nact, s0, s1);
}

static void render_seg(struct eng *e, int s0, int s1, float *L, float *R, float *mg, bool run)
{
	uint64_t vinc[ENG_VOICES];
	float *g = e->rs[0], *x = e->rs[1], *fv = e->rs[2], *kl = e->rs[3], *kr = e->rs[4];
	float *tgm = e->rs[5], *mu = e->rs[6];
	int nact = 0;

	int hs = e->hs; /* a sample = 2^hs output frames: steps and ramps by that */

	for (int n = 0; n < ENG_VOICES; n++) {
		vinc[n] = e->voice[n].tl >= 0 ? voice_inc(e, n) << hs : 0;
	}
	for (int j = 0; j < ENG_SONGS; j++) { /* the running timelines: fixed within a segment */
		if (e->tl[j].used && e->tl[j].run) {
			e->tinc[j] = tl_inc(e, &e->tl[j]) << hs;
			e->act[nact++] = (uint8_t)j;
		}
	}
	e->seg_s0 = s0;
	bool tflat = !e->tg.left; /* the transport's gain holds over the segment */

	if (!(e->tg.left | e->master.left)) { /* at rest: nothing to step */
		float a = e->tg.v, b = e->master.v * e->master.v;

		for (int i = s0; i < s1; i++) {
			tgm[i] = a;
			mg[i] = b;
		}
	} else {
		for (int i = s0; i < s1; i++) {
			tgm[i] = e->tg.v;
			mg[i] = e->master.v * e->master.v;
			rstep(e, &e->tg);
			rstep(e, &e->master);
		}
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		TAP(ENG_TAP_D0 + n, L, R, s0, s1);
		struct eng_slot *s = &e->slot[n];
		bool live = e->lv.vn >= 0 && e->lv.slot == n;
		const float *tg = live ? live_one : tgm; /* a live slot sounds without the transport */
		/* a slot with effects renders apart; the duck's key is its slot pre-fader */
		float *l = e->fxs >> n & 1u ? e->sl[n][0] : e->bk.dir >> n & 1u ? e->cy[0] : L;
		float *r = e->fxs >> n & 1u ? e->sl[n][1] : e->bk.dir >> n & 1u ? e->cy[1] : R;
		bool key = n == e->dkey, xf = s->vb >= 0 && !e->voice[s->vb].hold, tap = n == e->ctap;
		/* cut, ramp done: all gains 0 (a chord source renders on: its tap is before the cut) */
		bool quiet = s->mute.v == 0.0f && !s->mute.left && !tap, skip = quiet, flat = false, gz = false;

		if (!key && !tap && !xf && !s->vol.left && !s->lvol.left && !s->mute.left) {
			/* the faders rest (a lane's volume offset, if any, rests too) */
			float vv = s->lvol.v != 0.0f ? clampf(s->vol.v + s->lvol.v, 0.0f, 1.0f) : s->vol.v;
			float m0 = s->mute.v;

			if (!live && (!run || vv * m0 == 0.0f)) {
				/* stopped, or the fader at its bottom: every gain is 0, as for a cut slot
				 * (the voices' positions run on, their history is filled when they sound;
				 * not with a lane following the slot: it reads the stem under the fader)
				 */
				gz = true; /* (written when a voice renders all the same) */
				skip = !run || !(e->fmask >> n & 1u);
			} else if (live || tflat) { /* one gain over the segment */
				float g0 = tg[s0] * vv * vv * m0;

				for (int i = s0; i < s1; i++) {
					g[i] = g0;
				}
				flat = true;
			} else {
				for (int i = s0; i < s1; i++) {
					g[i] = tg[i] * vv * vv * m0; /* this order: bit-exact dry */
				}
			}
		} else if (!key && !tap && !xf && !s->vol.left && !s->mute.left) {
			/* only a lane moves the volume: the gain ramps linearly over its block */
			float a = clampf(s->vol.v + s->lvol.v, 0.0f, 1.0f), m0 = s->mute.v;

			ramp_adv(&s->lvol, (uint32_t)(s1 - s0) << hs);
			float b = clampf(s->vol.v + s->lvol.v, 0.0f, 1.0f), g0 = a * a * m0;
			float dg = (b * b * m0 - g0) / (float)(s1 - s0);

			for (int i = s0; i < s1; i++) {
				g0 += dg;
				g[i] = tg[i] * g0;
			}
		} else {
			for (int i = s0; i < s1; i++) {
				float vv = s->lvol.v != 0.0f ? clampf(s->vol.v + s->lvol.v, 0.0f, 1.0f)
							     : s->vol.v;

				fv[i] = vv * vv;
				mu[i] = s->mute.v;
				g[i] = tap ? tg[i]
				       : key ? tg[i] * s->mute.v
					     : tg[i] * vv * vv * s->mute.v;
				rstep(e, &s->vol);
				rstep(e, &s->lvol);
				rstep(e, &s->mute);
				if (xf) {
					x[i] = s->x.v;
					rstep(e, &s->x);
				}
			}
		}
		key |= tap; /* both render pre-fader into kl / kr */
		int64_t pa = s->va >= 0 ? e->voice[s->va].ipos : 0, pb = s->vb >= 0 ? e->voice[s->vb].ipos : 0;
		if (key) {
			memset(&kl[s0], 0, sizeof(float) * (size_t)(s1 - s0));
			memset(&kr[s0], 0, sizeof(float) * (size_t)(s1 - s0));
		}
		/* the slot's voices, a then b */
		if (xf && s->va >= 0 && !(skip && voice_skip(e, s->va, s1 - s0, run, vinc[s->va]))) {
			voice_seg(e, s->va, s0, s1, g, x, 1, key ? kl : l, key ? kr : r, run, vinc[s->va],
				  false);
		}
		if (xf && !(skip && voice_skip(e, s->vb, s1 - s0, run, vinc[s->vb]))) {
			voice_seg(e, s->vb, s0, s1, g, x, 2, key ? kl : l, key ? kr : r, run, vinc[s->vb],
				  false);
		} else if (!xf && s->va >= 0 &&
			   !(skip && voice_skip(e, s->va, s1 - s0, run, vinc[s->va]))) {
			if (gz) {
				memset(&g[s0], 0, sizeof(float) * (size_t)(s1 - s0));
			}
			voice_seg(e, s->va, s0, s1, g, x, 0, key ? kl : l, key ? kr : r, run, vinc[s->va],
				  flat);
		}
		if (live) {
			live_render(&e->lv.l, &g[s0], &(key ? kl : l)[s0], &(key ? kr : r)[s0], s1 - s0);
		}
		if (tap) { /* pre-gain: the stem chord's source; the key after the cut */
			bool dk = n == e->dkey;

			for (int i = s0; i < s1; i++) {
				float m = 0.5f * (kl[i] + kr[i]);

				l[i] += fv[i] * mu[i] * kl[i];
				r[i] += fv[i] * mu[i] * kr[i];
				e->csig[i] = m;
				if (dk) {
					e->key[i] = mu[i] * m;
				}
			}
		} else if (key) {
			for (int i = s0; i < s1; i++) {
				l[i] += fv[i] * kl[i];
				r[i] += fv[i] * kr[i];
				e->key[i] = 0.5f * (kl[i] + kr[i]);
			}
		}
		if (e->fmask >> n & 1u && !quiet) { /* a lane follows the slot (a cut one reads 0) */
			fol_scan(e, n, s->va, pa);
			fol_scan(e, n, xf ? s->vb : -1, pb);
		}
	}
	TAP(ENG_TAP_CHORD, L, R, s0, s1);
	if (run && !e->brk.src) { /* a brake's source block: the timelines keep real time */
		tl_adv(e, nact, s0, s1);
	}
}

/* At a block start: new voices whose ring is full, and underrun voices, pick up. */
static void recover(struct eng *e)
{
	rev_back(e);
	for (int n = 0; n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		if (v->tl < 0 || v->hold || !v->under) {
			continue;
		}
		if (v->fill) {
			if (!ring_ready(e, n)) {
				continue;
			}
			v->fill = false;
		}
		(void)reprime(e, v, v->ipos, v->frac);
	}
}

/* A song ended: cue what plays next: the song cued by hand, else the list's next song (scenes and
 * jams stepped over). The last one, a jam, a MIDI clock, a held key: nothing, it stays stopped.
 */
static void song_after(struct eng *e)
{
	int at = -1, to = -1;

	if (e->lead < 0 || e->jam.mode != ENG_JAM_IDLE || e->ck.on || e->keys) {
		return;
	}
	for (int i = 0; i < e->nitems; i++) {
		at = at < 0 && e->items[i].kind == ENG_IT_SONG && e->items[i].lba == e->tl[e->lead].song.lba ? i : at;
	}
	if (at < 0) {
		return;
	}
	if (e->items[e->cue_idx].kind == ENG_IT_SONG && e->items[e->cue_idx].lba != e->items[at].lba) {
		to = e->cue_idx;
	}
	for (int i = at + 1; to < 0 && i < e->nitems; i++) {
		to = e->items[i].kind == ENG_IT_SONG ? i : to;
	}
	if (to < 0) {
		return;
	}
	e->cue_idx = (uint16_t)to;
	e->show_cue = e->blk + CUE_SHOW;
	e->cue = (int8_t)tl_find(e, e->items[to].lba);
	e->hdr_want = e->cue >= 0 ? -1 : (int16_t)to;
	e->next_up = true;
	gc(e);
}

/* ... and play it: its header read, every slot on it, then its first blocks. A key lets it go. */
static void song_next(struct eng *e)
{
	if (e->playing || e->keys) {
		e->next_up = false;
		return;
	}
	if (e->cue < 0) {
		e->next_up = e->hdr_want >= 0 || e->rd.busy; /* (a broken one: its nack, stopped) */
		return;
	}
	if (e->lead != e->cue) {
		e->mixdir = 1;
		for (int n = 0; n < ENG_SLOTS; n++) {
			e->slot[n].noroll = false;
		}
		e->next_up = skip_take(e) && e->lead == e->cue;
		return;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->slot[n].va >= 0 && !ring_ready(e, e->slot[n].va)) {
			return;
		}
	}
	e->next_up = false;
	transport(e, true);
}

/* The end of every song that sounds: stop, and rewind once the stop's fade is done (rewound
 * at once, the fade block would play the songs' first frames and move them on a block).
 */
static void song_end(struct eng *e)
{
	bool any = false, all = true, rew = e->rew;

	if (e->rew && (e->playing || (!e->tg.left && e->tg.v <= 0.0f))) {
		for (int j = 0; !e->playing && j < ENG_SONGS; j++) {
			if (e->tl[j].used) {
				e->tl[j].S = 0;
				e->tl[j].sfrac = 0;
				reprime_aligned(e, j);
			}
		}
		e->rew = false; /* played on in the fade: from the end (it ends again) */
	}
	if (rew && !e->rew && !e->playing) {
		song_after(e);
	} else if (e->next_up) {
		song_next(e);
	}

	for (int n = 0; n < ENG_VOICES; n++) {
		const struct eng_voice *v = &e->voice[n];

		if (v->tl >= 0 && !v->hold) {
			any = true;
			all &= e->tl[v->tl].S >= tl_end(&e->tl[v->tl]);
		}
	}
	if (!e->playing || !any || !all) {
		return;
	}
	transport(e, false);
	loop_off(e);
	e->rew = true;
}

/* ---- the brake on the master bus (tape_on) ---- */

/* granular's window is the wash's line */
static bool win_busy(const struct eng *e)
{
	return e->tape != TAPE_OFF && e->brk.st == ENG_BRAKE_WASH;
}

/* crush: the output's bits and rate fall with the speed; gone at a stop */
static void crush_run(struct eng *e, int16_t *out)
{
	float a = 1.0f - e->tape_v;

	if (a <= 0.0f) {
		return;
	}
	int sh = (int)(a * 14.0f), hold = 1 + (int)(a * a * 31.0f);
	int32_t mask = ~((1 << sh) - 1);
	float g = clampf((1.0f - a) * 4.0f, 0.0f, 1.0f);
	int16_t *h = e->brk.hold[0];

	for (int i = 0; i < ENG_BLOCK; i++) {
		if (e->brk.cn == 0) {
			h[0] = (int16_t)(out[2 * i] & mask);
			h[1] = (int16_t)(out[2 * i + 1] & mask);
		}
		e->brk.cn = e->brk.cn + 1 >= hold ? 0 : (uint8_t)(e->brk.cn + 1);
		out[2 * i] = (int16_t)((float)h[0] * g);
		out[2 * i + 1] = (int16_t)((float)h[1] * g);
	}
}

/* wash: grains of the line (24 kHz mono, stored at half scale), each a delay of
 * 100-300 ms and 50-100 ms long (the second an octave up when there is room), triangle
 * windows; their sum fed back through a one-pole (rising: 0.3 -> 0.9) while the dry goes
 * (gone at half the ramp) and the input to the line fades; the wet fades in fast and out over
 * the ramp's last quarter: nothing at a stop. The wash writes the line from its start (its
 * first grains are the mix since the press).
 */
#define WASH_LEN  1200 /* stored samples: 50 ms .. 2x */
#define WASH_BACK 2400 /* 100 ms .. 3x */

static void wash_run(struct eng *e, float *L, float *R)
{
	uint8_t *line = (uint8_t *)e->grain.buf;
	uint16_t head = e->line.w, fill = e->line.fill;
	float a = 1.0f - e->tape_v;
	float dry = clampf(1.0f - 2.0f * a, 0.0f, 1.0f), fb = 0.3f + 0.6f * a, in = 1.0f - a;
	float wg = clampf(3.0f * a, 0.0f, 1.0f) * clampf(4.0f * (1.0f - a), 0.0f, 1.0f);

	int st = 2 >> e->hs; /* samples a stored one: 2 at 48 kHz, 1 at 24 */

	for (int i = 0; i < ENG_BLOCK >> e->hs; i += st) {
		float wet = 0.0f;

		for (int g = 0; g < 2; g++) {
			if (e->brk.ga[g] >= e->brk.gl[g]) { /* a new grain */
				uint32_t h = (uint32_t)(e->M + ((int64_t)i << e->hs) + 7919 * g) * 0x9E3779B1u;

				h ^= h >> 15;
				h *= 0x85EBCA77u;
				h ^= h >> 13;
				uint16_t len = (uint16_t)(WASH_LEN + h % WASH_LEN);
				uint32_t back = WASH_BACK + (h >> 12) % (2 * WASH_BACK);

				back = back < fill ? back : fill;
				e->brk.ga[g] = 0;
				e->brk.gl[g] = back > 64 ? len : 0;
				e->brk.gb[g] = (uint16_t)back;
				e->brk.gi[g] = 2.0f / (float)len;
				if (!e->brk.gl[g]) {
					continue; /* nothing written yet */
				}
			}
			uint16_t age = e->brk.ga[g], len = e->brk.gl[g];
			bool oct = g == 1 && e->brk.gb[g] > len + 2; /* reads toward the head, never past it */
			uint32_t at = (uint32_t)head + ECHO_LINE - e->brk.gb[g] + (oct ? age : 0u);
			float t = (float)age * e->brk.gi[g] - 1.0f;

			at = at >= ECHO_LINE ? at - ECHO_LINE : at; /* < 3 lines: no divide */
			at = at >= ECHO_LINE ? at - ECHO_LINE : at;
			wet += (1.0f - (t < 0.0f ? -t : t)) * fx_mu_dec[line[at]];
			e->brk.ga[g] = (uint16_t)(age + 1);
		}
		e->brk.lp += 0.5f * (wet - e->brk.lp);
		float x = st == 2 ? 0.25f * (L[i] + R[i] + L[i + 1] + R[i + 1]) : 0.5f * (L[i] + R[i]);

		line[head] = fx_mu_enc(0.5f * in * x + 0.5f * fb * e->brk.lp); /* stored at half scale */
		fill += fill < ECHO_LINE;
		float o = 2.0f * wg * wet;

		for (int j = i; j < i + st; j++) {
			L[j] = L[j] * dry + o;
			R[j] = R[j] * dry + o;
		}
		head = head + 1 == ECHO_LINE ? 0 : (uint16_t)(head + 1);
	}
	e->line.w = head;
	e->line.fill = fill;
}

/* Pending actions fire on their point, sample-exact, in press order: the segments before them
 * rendered (seg), or with a tape brake's bus only the timelines run (tl_run).
 */
static int pend_run(struct eng *e, float *L, float *R, float *mg, bool audio)
{
	int s0 = 0;

	while (e->playing) {
		int bi = -1;

		for (int i = 0; i < e->npend; i++) {
			if (e->pend[i].at < e->M + ENG_BLOCK && (bi < 0 || e->pend[i].at < e->pend[bi].at)) {
				bi = i;
			}
		}
		if (bi < 0) {
			break;
		}
		struct eng_pend p = e->pend[bi];
		/* e->M = this block's first frame; at 24 kHz the first sample on or after it */
		int off = (int)((p.at - e->M + (1 << e->hs) - 1) >> e->hs);

		off = off < s0 ? s0 : off;
		memmove(&e->pend[bi], &e->pend[bi + 1], sizeof(p) * (size_t)(e->npend - bi - 1));
		e->npend--;
		if (audio) {
			render_seg(e, s0, off, L, R, mg, true);
		} else {
			tl_run(e, s0, off);
		}
		s0 = off;
		act(e, p.act, p.arg, p.anchor, off << e->hs);
	}
	return s0;
}

/* A block of the mix into out: the output (rt), or a tape brake's source block (its own time:
 * no pending action, the timelines hold, brk.src).
 */
/* The chord sound's decimator 48 -> 24 kHz: a half-band (Kaiser 5, 8 taps a side), flat to
 * 9.6 kHz (+-0.04 dB), -52 dB above 14.4 kHz.
 */
static const float hb[ENG_DN_K] = {0.63184326f, -0.19629739f, 0.10200048f, -0.05823378f,
				   0.03299897f, -0.01752942f, 0.00820151f, -0.00298363f};

/* n samples at 24 kHz -> 2n frames: the even ones the input UP_K samples back (0.17 ms), the
 * odd ones the half-band between (Kaiser 4, 4 taps a side: +-0.06 dB to 8 kHz, -0.9 dB at
 * 9.6 kHz, images -20 dB at 14.4 kHz and -43 dB from 16 kHz); h = the last 2 UP_K - 1 inputs.
 * Written out tap by tap (a loop over the taps cost twice the cycles on the device). A silent
 * block on a silent history is zeros and nothing runs: true. x is copied first: y may be x.
 */
static bool upsample(float *h, const float *x, float *y, int n)
{
	const float h0 = 0.62260082f, h1 = -0.16600833f, h2 = 0.06104649f, h3 = -0.01763898f;
	float b[2 * ENG_UP_K - 1 + ENG_BLOCK / 2];
	uint32_t nz = 0, w;

	memcpy(b, h, sizeof(float) * (2 * ENG_UP_K - 1));
	memcpy(b + 2 * ENG_UP_K - 1, x, sizeof(float) * (size_t)n);
	for (int i = 0; i < n + 2 * ENG_UP_K - 1; i++) {
		memcpy(&w, &b[i], sizeof(w));
		nz |= w;
	}
	if (!(nz << 1)) { /* (+-0) */
		memset(y, 0, sizeof(float) * (size_t)(2 * n));
		return true;
	}
	for (int i = 0; i < n; i++) {
		const float *p = b + i + ENG_UP_K - 1;

		y[2 * i] = p[0];
		y[2 * i + 1] = h0 * (p[0] + p[1]) + h1 * (p[-1] + p[2]) + h2 * (p[-2] + p[3]) + h3 * (p[-3] + p[4]);
	}
	memcpy(h, b + n, sizeof(float) * (2 * ENG_UP_K - 1));
	return false;
}

/* 2n frames at 48 kHz -> n samples (mono); h = the last 4 DN_K - 2 inputs. */
static void decimate(float *h, const float *x, float *y, int n)
{
	float b[4 * ENG_DN_K - 2 + ENG_BLOCK];

	memcpy(b, h, sizeof(float) * (4 * ENG_DN_K - 2));
	memcpy(b + 4 * ENG_DN_K - 2, x, sizeof(float) * (size_t)(2 * n));
	for (int i = 0; i < n; i++) {
		const float *p = b + 2 * i + 2 * ENG_DN_K - 1;
		float s = p[0];

		for (int k = 0; k < ENG_DN_K; k++) {
			s += hb[k] * (p[-2 * k - 1] + p[2 * k + 1]);
		}
		y[i] = 0.5f * s;
	}
	memcpy(h, b + 2 * n, sizeof(float) * (4 * ENG_DN_K - 2));
}

static void mix(struct eng *e, int16_t *out, bool rt)
{
	float L[ENG_BLOCK], R[ENG_BLOCK], mg[ENG_BLOCK];
	int nb = ENG_BLOCK >> e->hs;
	size_t zb = sizeof(float) * (size_t)nb; /* a 24 kHz block has half the samples */
	bool sil = false;
	bool run = e->playing || e->tg.left || e->tg.v > 0.0f, mflat = !e->master.left;

	/* stopped, silent and untouched for a second, no chord sound, no live input, no brake:
	 * nothing can sound, the block is zeros (an input or a start renders again)
	 */
	if (rt && !run && e->quiet >= ENG_MS(1000) && !e->ch.on && e->lv.vn < 0 && e->tape == TAPE_OFF) {
		memset(out, 0, sizeof(int16_t) * 2 * ENG_BLOCK);
		return;
	}
	memset(L, 0, zb);
	memset(R, 0, zb);
	for (int n = 0; n < ENG_SLOTS; n++) { /* only the slots rendering apart read sl[] */
		if (e->fxs >> n & 1u) {
			memset(e->sl[n][0], 0, zb);
			memset(e->sl[n][1], 0, zb);
		}
	}
	memset(e->sb[0], 0, zb);
	memset(e->sb[1], 0, zb);
	memset(e->cy[0], 0, zb); /* the wash's bus (the slots' outputs, bk_mix) */
	memset(e->cy[1], 0, zb);
	memset(e->key, 0, zb);
	memset(e->csig, 0, zb);
	int s0 = rt && run ? pend_run(e, L, R, mg, true) : 0;

	render_seg(e, s0, nb, L, R, mg, run);
	/* the master gain rested over the block: one value (x 2^-15: the same products) */
	mflat = mflat && !e->master.left && mg[0] == mg[nb - 1];
#ifdef SP1LL_TAPS
	mflat = false; /* (the gain's tap reads every frame) */
#endif
	ST(ENG_ST_VOICE);
	chord_mix(e, L, R);
	ST(ENG_ST_CHORD);
	fx_post(e, L, R);
	for (int i = 0; e->fmask & 16u && i < nb; i++) { /* the master follower's peak */
		float a = L[i] < 0.0f ? -L[i] : L[i], b = R[i] < 0.0f ? -R[i] : R[i];

		a = a > b ? a : b;
		e->fol[4].pk = a > e->fol[4].pk ? a : e->fol[4].pk;
	}
	ST(ENG_ST_MASTER);
	gr_roll(e, L, R);
	if (rt && e->tape != TAPE_OFF && e->brk.st == ENG_BRAKE_WASH) {
		wash_run(e, L, R);
	}
	ST(ENG_ST_WASH);
	if (bed_on(e) && e->playing) {
		/* The lo-fi tape bed: brown noise on top of the finished mix, whatever is cut or turned
		 * down, after the master chain, the grains, the band bank and the echoes (none of them
		 * takes it: a wash or a feedback never multiplies it), under the master volume; silent
		 * when stopped. Its level is the tuning record's bed_lvl (0 = off). White noise from the
		 * master frame (a replay hears the same) through a leaky integrator (brown, -6 dB /
		 * octave).
		 */
		float lvl = (float)e->cfg.bed;

		for (int i = 0; i < nb; i++) {
			uint32_t h = (uint32_t)(e->M + ((int64_t)i << e->hs)) * 0x9E3779B1u;

			h ^= h >> 15;
			h *= 0x85EBCA77u;
			h ^= h >> 13;
			e->hbn = (e->hbn + 0.02f * ((float)(int32_t)h * (1.0f / 2147483648.0f))) * (1.0f / 1.02f);
			L[i] += lvl * e->hbn;
			R[i] += lvl * e->hbn;
		}
	}
	ST(ENG_ST_BED);
	if (e->hs) { /* to 48 kHz: the master gain held over each pair */
		sil = upsample(e->up[0], L, L, nb);
		sil = upsample(e->up[1], R, R, nb) && sil;
		for (int i = ENG_BLOCK - 1; !mflat && i >= 0; i--) {
			mg[i] = mg[i >> 1];
		}
#ifdef SP1LL_TAPS
		for (int k = 0; k < ENG_TAP_OUT; k++) { /* the stage taps, linear to 48 kHz */
			for (int c = 0; c < 2; c++) {
				float *t = eng_tap[k][c];

				for (int i = nb - 1; i >= 0; i--) {
					float a = t[i], b = i + 1 < nb ? t[i + 1] : a;

					t[2 * i] = a;
					t[2 * i + 1] = 0.5f * (a + b);
				}
			}
		}
#endif
	}
	ST(ENG_ST_UP);
	if (!e->hs) { /* a silent mix (stopped, all cut, no tail): the output is zeros */
		uint32_t nz = 0, w;

		for (int i = 0; i < ENG_BLOCK; i++) {
			memcpy(&w, &L[i], sizeof(w));
			nz |= w;
			memcpy(&w, &R[i], sizeof(w));
			nz |= w;
		}
		sil = !(nz << 1);
	}
#ifdef SP1LL_TAPS
	sil = false;
#endif
	if (sil) {
		memset(out, 0, sizeof(int16_t) * 2 * ENG_BLOCK);
	}
	e->quiet = !rt ? e->quiet : sil ? (uint16_t)(e->quiet < UINT16_MAX ? e->quiet + 1 : e->quiet) : 0;
	float mk = mg[0] * (1.0f / 32768.0f);

	for (int i = 0; !sil && i < ENG_BLOCK; i++) {
		float l = mflat ? L[i] * mk : L[i] * mg[i] * (1.0f / 32768.0f);
		float r = mflat ? R[i] * mk : R[i] * mg[i] * (1.0f / 32768.0f);

		eng_soft_limit(&l);
		eng_soft_limit(&r);
#ifdef SP1LL_TAPS
		eng_tap[ENG_TAP_OUT][0][i] = l;
		eng_tap[ENG_TAP_OUT][1][i] = r;
		eng_tap[ENG_TAP_MG][0][i] = eng_tap[ENG_TAP_MG][1][i] = mg[i];
#endif
		l *= 32767.0f;
		r *= 32767.0f;
		out[2 * i] = (int16_t)(l < 0.0f ? l - 0.5f : l + 0.5f);
		out[2 * i + 1] = (int16_t)(r < 0.0f ? r - 0.5f : r + 0.5f);
	}
	if (rt && e->tape != TAPE_OFF && e->brk.st == ENG_BRAKE_CRUSH) {
		crush_run(e, out);
	}
	ST(ENG_ST_OUT);
}

/* tape: the output plays the source blocks at tape_v (Q32 steps through brk.hold; a block is
 * rendered when the position leaves the last one: at most one an output block), linear
 * between frames; quiet below 1/16 speed (silence at the stop), the block before the landing
 * fades out. The timelines and pending actions keep real time.
 */
static void tape_bus(struct eng *e, int16_t *out)
{
	uint64_t inc = (uint64_t)(e->tape_v * 4294967296.0f);
	float g = clampf(e->tape_v * 16.0f, 0.0f, 1.0f);
	float dg = e->brk.fade ? g * (1.0f / ENG_BLOCK) : 0.0f;
	int s0 = pend_run(e, NULL, NULL, NULL, false);

	if (e->playing) {
		tl_run(e, s0, ENG_BLOCK >> e->hs);
	}
	for (int i = 0; i < ENG_BLOCK; i++) {
		while (e->brk.k >= ENG_BLOCK) {
			memcpy(e->brk.prev, e->brk.hold[ENG_BLOCK - 1], sizeof(e->brk.prev));
			e->brk.src = true;
			mix(e, e->brk.hold[0], false);
			e->brk.src = false;
			e->brk.k = (int16_t)(e->brk.k - ENG_BLOCK);
		}
		const int16_t *a = e->brk.k ? e->brk.hold[e->brk.k - 1] : e->brk.prev;
		const int16_t *b = e->brk.hold[e->brk.k];
		float t = (float)e->brk.frac * (1.0f / 4294967296.0f);

		g -= dg;
		for (int c = 0; c < 2; c++) {
			float y = ((float)a[c] + (float)(b[c] - a[c]) * t) * g;

			out[2 * i + c] = (int16_t)(y < 0.0f ? y - 0.5f : y + 0.5f);
		}
		uint64_t acc = (uint64_t)e->brk.frac + inc;

		e->brk.frac = (uint32_t)acc;
		e->brk.k = (int16_t)(e->brk.k + (int)(acc >> 32));
	}
}

/* The block's rate (eng_hs), for the engine and the effects; a change starts the resampling
 * filters from silence (their history is of the other rate). Effects keep their state: a delay
 * line's tail plays one length at the other rate's pitch (a rate change is a 48 kHz song or
 * the live input coming into a lo-fi mix, or the last one leaving).
 */
static void rate_step(struct eng *e)
{
	uint8_t hs = (uint8_t)eng_hs(e);

	if (hs != e->hs) {
		memset(e->up, 0, sizeof(e->up));
		memset(e->cdn, 0, sizeof(e->cdn));
		e->hs = hs;
	}
	fx_hs = hs;
}

/* Key routing (cfg.vroute, engine.h ENG_VR_*): the live vol key's presses become the keys the
 * engine, a recording's log and a replay see (so a replay needs no setting); the dead key's
 * events are dropped. A tap goes down and up at its release as the live key; a hold sends the
 * dead key down at 250 ms and up at the release. Draw with vol+ out swaps them: taps are tap
 * tempo (vol+, timed by their releases), a hold the morph (vol-).
 */
static void route_send(struct eng *e, int k, bool dn)
{
	struct eng_ev ev = {.type = ENG_EV_KEY, .a = (uint8_t)k, .v = dn};

	jam_in(e, &ev);
}

static void route_tick(struct eng *e)
{
	if (e->vr.st == 1 && (int32_t)(e->blk - e->vr.at) >= (int32_t)TAP_BLOCKS) {
		e->vr.st = 2;
		route_send(e, e->vr.k, true);
	}
}

static void route_in(struct eng *e, const struct eng_ev *ev)
{
	int dead = e->cfg.vroute == ENG_VR_NO_UP ? ENG_VUP : ENG_VDN, live = ENG_VUP + ENG_VDN - dead;

	if (!e->cfg.vroute || ev->type != ENG_EV_KEY || (ev->a != ENG_VUP && ev->a != ENG_VDN)) {
		jam_in(e, ev);
	} else if (ev->a == dead) {
		/* the broken key: ignored */
	} else if (ev->v && !e->vr.st) {
		bool swap = dead == ENG_VUP && e->ctx == C_FN && e->draw.on;

		e->vr.st = 1;
		e->vr.at = e->blk;
		e->vr.t = (uint8_t)(swap ? dead : live); /* a tap */
		e->vr.k = (uint8_t)(swap ? live : dead); /* a hold */
	} else if (!ev->v && e->vr.st == 1) {
		e->vr.st = 0;
		route_send(e, e->vr.t, true);
		route_send(e, e->vr.t, false);
	} else if (!ev->v && e->vr.st == 2) {
		e->vr.st = 0;
		route_send(e, e->vr.k, false);
	}
}

void eng_render(struct eng *e, int16_t *out)
{
	struct eng_ev ev;

	ST_BEGIN();
	gl_step(e); /* before the inputs, a replay's too: the hand comes after the loop */
	jam_pre(e); /* a record start sees the state this block begins with; a replay's events */
	route_tick(e);
	while (q_get(&e->qin, &ev)) {
		e->quiet = 0;
		route_in(e, &ev);
	}
	while (q_get(&e->qio, &ev)) {
		e->quiet = 0;
		jam_in(e, &ev);
	}
	midi_step(e);
	jam_post(e);
	thaw_step(e);
	tick(e);
	chord_tick(e);
	tempo_step(e);
	tape_step(e);
	recover(e);
	live_step(e);
	br_step(e);
	rate_step(e);
	fx_control(e);
	ST(ENG_ST_CTL);
	if (e->tape != TAPE_OFF && e->brk.st == ENG_BRAKE_TAPE) {
		tape_bus(e, out);
	} else {
		mix(e, out, true);
		memcpy(e->brk.hold[ENG_BLOCK - 1], &out[2 * (ENG_BLOCK - 1)], sizeof(e->brk.prev));
	}
	if (e->playing) {
		e->M += ENG_BLOCK;
	}
	if (e->jam.ar == 2 && jam_rec(e)) {
		mrec_block(e, out); /* the master record: what was heard */
	}
	xdone(e);
	song_end(e);
	if (e->blk % 4 == 0 || e->rd.done) { /* every 8 ms, and right after a read */
		e->rd.done = false;
		schedule(e);
	}
	leds(e);
	jam_tail(e);
	ST(ENG_ST_TAIL);
	ST_END();
	e->blk++;
	e->T += ENG_BLOCK;
}

/* ---- jams (engine.h: struct eng_jam) ---- */

/* The start state block (CONTRACTS §12.5): the scene layout (slots, BPM, lead, chains, lanes),
 * then from JST_EXT the clock and, per slot (JST_SLOT + 28 n), the timeline's position.
 */
#define JST_EXT  336
#define JST_SLOT 388
enum { JF_REV = 1, JF_HALF = 2, JF_CHAIN = 8, JF_CUT = 16, JF_WAIT = 32 };
#define JAM_FILL_MAX ENG_MS(3000) /* a take waits this long for the rings, then starts anyway */

static void init_state(struct eng *e);
static void on_key(struct eng *e, int k, bool dn);
static void apply(struct eng *e, const struct eng_ev *ev);
static bool ring_ready(const struct eng *e, int n);
static void master_step(struct eng *e, int d);
static void layer_home(struct eng *e);
static float rnd01(uint32_t *s);
static void wr32(uint8_t *p, uint32_t v);

static uint16_t crc16_up(uint16_t c, const uint8_t *p, uint32_t n)
{
	while (n--) {
		c ^= (uint16_t)(*p++ << 8);
		for (int k = 0; k < 8; k++) {
			c = c & 0x8000u ? (uint16_t)(c << 1 ^ 0x1021u) : (uint16_t)(c << 1);
		}
	}
	return c;
}

uint16_t eng_crc16(const uint8_t *p, uint32_t n)
{
	return crc16_up(0xFFFFu, p, n);
}

static void wr64(uint8_t *p, uint64_t v)
{
	wr32(p, (uint32_t)v);
	wr32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t rd64(const uint8_t *p)
{
	return rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static void wr16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static float u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}

static int uleb(uint8_t *b, uint32_t v)
{
	int n = 0;

	do {
		b[n] = (uint8_t)(v & 0x7Fu);
		v >>= 7;
		b[n++] |= v ? 0x80u : 0u;
	} while (v);
	return n;
}

/* The log's ring: the audio thread writes while recording (the app drains), the app writes
 * while a jam plays (the audio thread reads). A full ring drops the event, counted.
 */
/* The ring a recording writes: the log's, or an overdub's (its own: the log's feeds the replay) */
_Static_assert(ENG_MREC_RING <= 2 * ENG_CACHE_B - 2, "the overdub's blocks after the write ring");
#define OD_RING(e) (&(e)->cache_b[3][ENG_CACHE_B - 2][0])

uint8_t *eng_jam_odblk(struct eng *e)
{
	return &e->cache_b[3][ENG_CACHE_B - 1][0];
}

/* A replay that may loop (never an overdub) keeps its start state in the same block, for the
 * loop point: voice 8's cache is a block shorter while it plays (jam_st0_hold).
 */
#define JAM_ST0(e) ((e)->cache_b[3][ENG_CACHE_B - 1])

static void jam_st0_hold(struct eng *e, bool on)
{
	struct eng_voice *v = &e->voice[ENG_VOICES - 1];

	v->ncache = ENG_CACHE_B - on;
	v->npath = v->ncache - 4;
}

static bool jam_w(struct eng *e, const uint8_t *b, int n)
{
	struct eng_jam *J = &e->jam;
	uint8_t *r = J->od ? OD_RING(e) : J->ring;
	unsigned sz = J->od ? ENG_OD_RING : ENG_JAM_RING;
	atomic_uint *hp = J->od ? &J->oh : &J->head, *tp = J->od ? &J->ot : &J->tail;
	unsigned h = atomic_load_explicit(hp, memory_order_relaxed);
	unsigned t = atomic_load_explicit(tp, memory_order_acquire);

	if (sz - (h - t) < (unsigned)n) {
		J->lost++;
		return false;
	}
	for (int i = 0; i < n; i++) {
		r[(h + (unsigned)i) % sz] = b[i];
	}
	atomic_store_explicit(hp, h + (unsigned)n, memory_order_release);
	return true;
}

static bool jam_put(struct eng *e, uint8_t code, const uint8_t *pay, int np)
{
	struct eng_jam *J = &e->jam;
	uint32_t *last = J->od ? &J->wlast : &J->last; /* an overdub's reader keeps J->last */
	uint8_t b[16];
	int n = uleb(b, J->at - *last);

	b[n++] = code;
	if (np) { /* pay may be NULL */
		memcpy(b + n, pay, (size_t)np);
	}
	if (!jam_w(e, b, n + np)) {
		return false;
	}
	*last = J->at; /* a dropped event: the next delta still counts from the last written */
	return true;
}

/* A recording is being written: REC, or an overdub's pass. */
static bool jam_rec(const struct eng *e)
{
	return e->jam.mode == ENG_JAM_REC || (e->jam.od && e->jam.mode == ENG_JAM_PLAY);
}

static void jam_out(struct eng *e, uint8_t code, const uint8_t *pay, int np)
{
	if (jam_rec(e)) {
		(void)jam_put(e, code, pay, np);
	}
}

static void jam_wake(struct eng *e)
{
	if (e->port.jam) {
		e->port.jam(e->port.ctx);
	}
}

/* ---- master record (engine.h): the write ring in voices 7-8's caches ---- */

_Static_assert(ENG_MREC_RING <= 2 * ENG_CACHE_B, "the write ring in voices 7-8's caches");

uint8_t *eng_mrec_blk(struct eng *e, uint32_t i)
{
	uint32_t k = (atomic_load_explicit(&e->jam.atail, memory_order_relaxed) + i) % ENG_MREC_RING;

	return &e->cache_b[2 + k / ENG_CACHE_B][k % ENG_CACHE_B][0];
}

uint32_t eng_mrec_avail(const struct eng *e)
{
	return atomic_load_explicit(&e->jam.ahead, memory_order_acquire) -
	       atomic_load_explicit(&e->jam.atail, memory_order_relaxed);
}

uint32_t eng_mrec_run(const struct eng *e, uint32_t i)
{
	uint32_t k = (atomic_load_explicit(&e->jam.atail, memory_order_relaxed) + i) % ENG_MREC_RING;

	/* contiguous to the end of the ring (cache_b rows 2 and 3 are adjacent) */
	return ENG_MREC_RING - k;
}

void eng_mrec_done(struct eng *e, uint32_t n)
{
	atomic_store_explicit(&e->jam.atail,
			      atomic_load_explicit(&e->jam.atail, memory_order_relaxed) + n,
			      memory_order_release);
}

/* The ring block the encoder fills (its head), or NULL: dropped. */
static uint8_t *mrec_cur(struct eng *e)
{
	struct eng_jam *J = &e->jam;
	uint32_t k = atomic_load_explicit(&J->ahead, memory_order_relaxed) % ENG_MREC_RING;

	return J->askip ? NULL : &e->cache_b[2 + k / ENG_CACHE_B][k % ENG_CACHE_B][0];
}

/* Up to n frames into the ring, within one ADPCM block: the frames taken. At a block start the
 * ring's room decides (full: the block is dropped, the step index waits).
 */
static int mrec_run(struct eng *e, const int16_t *in, int n)
{
	struct eng_jam *J = &e->jam;
	bool first = J->enc.k == 0;

	if (first) {
		J->askip = eng_mrec_avail(e) >= ENG_MREC_RING;
		J->agap += J->askip && J->agap < 0xFFFFu;
		J->adrop += J->askip;
	}
	uint8_t *b = mrec_cur(e);

	if (!b) {
		int m = ADPCM_FRAMES - J->enc.k < n ? ADPCM_FRAMES - J->enc.k : n;

		J->enc.k = (uint16_t)((J->enc.k + m) % ADPCM_FRAMES);
		return m;
	}
	int m = adpcm_enc_run(&J->enc, b, in, n);

	if (first && J->agap) { /* the blocks dropped before this one */
		b[3] = (uint8_t)J->agap;
		b[7] = (uint8_t)(J->agap >> 8);
		J->agap = 0;
	}
	if (J->enc.k == 0) {
		atomic_store_explicit(&J->ahead, atomic_load_explicit(&J->ahead, memory_order_relaxed) + 1u,
				      memory_order_release);
	}
	return m;
}

/* One audio block of the output into the ring. */
static void mrec_block(struct eng *e, const int16_t *out)
{
	for (int i = 0; i < ENG_BLOCK;) {
		i += mrec_run(e, out + 2 * i, ENG_BLOCK - i);
	}
}

/* The recording ends (stop, exit): the last block padded with silence, the reserve let go. */
static void mrec_end(struct eng *e)
{
	static const int16_t zero[2 * ENG_BLOCK];
	struct eng_jam *J = &e->jam;

	while (J->ar == 2 && J->enc.k) {
		(void)mrec_run(e, zero, ENG_BLOCK);
	}
	J->ar = 0;
}

/* The checkpoint: crc16 over the fixed-point state that positions depend on (clock, grid,
 * each slot's sources and their song frames, the lanes' steps), never a float.
 */
static uint16_t jam_ck(const struct eng *e)
{
	uint8_t b[40];
	uint16_t c = 0xFFFFu;

	wr32(b, e->jam.at);
	wr64(b + 4, (uint64_t)e->M);
	wr32(b + 12, e->bpm);
	wr64(b + 16, (uint64_t)e->g0_q);
	b[24] = e->g0_k;
	b[25] = e->playing;
	c = crc16_up(c, b, 26);
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];

		for (int w = 0; w < 2; w++) {
			int vn = w ? s->vb : s->va;
			const struct eng_voice *v = vn >= 0 ? &e->voice[vn] : NULL;
			const struct eng_tl *t = v && v->tl >= 0 ? &e->tl[v->tl] : NULL;

			memset(b, 0, 20);
			if (t) {
				wr32(b, t->song.uid);
				wr64(b + 4, (uint64_t)tl_out(t, t->S)); /* (the song's frame; a baked track's fraction is let go) */
				wr32(b + 12, t->bstep ? 0 : t->sfrac);
				b[16] = v->stem;
				b[17] = (uint8_t)v->dir;
			}
			b[18] = (uint8_t)(s->cut | s->rev << 1 | s->half << 2);
			c = crc16_up(c, b, 20);
		}
	}
	for (int i = 0; i < ENG_LANES; i++) {
		wr64(b, (uint64_t)e->lane[i].k);
		c = crc16_up(c, b, 8);
	}
	return c;
}

/* A song's extent as the catalog has it, enough for the header check: its stems and notes. */
static uint32_t song_extent(const struct eng_song *s)
{
	uint32_t end = s->lba + 1;

	for (int k = 0; k < ENG_SLOTS; k++) {
		uint32_t z = s->stem[k].lba + s->stem[k].blocks;

		end = s->stem[k].blocks && z > end ? z : end;
	}
	if (s->notes && s->lba + s->notes + s->notes_len > end) {
		end = s->lba + s->notes + s->notes_len;
	}
	if (s->nbake) { /* the bakes and their table */
		end = s->bake + (uint32_t)(s->nbake * __builtin_popcount(s->bgrp)) * s->blen + 1;
	}
	return end - s->lba;
}

static void jam_capture(const struct eng *e, uint8_t *b)
{
	int lead = 255;

	memset(b, 0, 512);
	memcpy(b, ENG_JST_MAGIC, 8);
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		uint8_t *p = b + 8 + 16 * n, *q = b + JST_SLOT + 28 * n;

		p[13] = (uint8_t)((s->rev ? JF_REV : 0) | (s->half ? JF_HALF : 0) | JF_CHAIN |
				  (s->cut ? JF_CUT : 0) | (s->wait ? JF_WAIT : 0));
		if (s->va >= 0 && e->voice[s->va].tl >= 0) {
			const struct eng_voice *v = &e->voice[s->va];
			const struct eng_tl *t = &e->tl[v->tl];

			wr32(p, t->song.uid);
			wr32(p + 4, t->song.lba);
			wr32(p + 8, song_extent(&t->song));
			p[12] = v->stem;
			p[14] = (uint8_t)(clampf(s->mac.v, 0.0f, 1.0f) * 255.0f + 0.5f);
			wr64(q, (uint64_t)tl_out(t, t->S));
			wr32(q + 8, t->bstep ? 0 : t->sfrac);
			lead = v->tl == e->lead && lead == 255 ? n : lead;
		}
		wr32(q + 12, f2u(s->vol.v));
		wr32(q + 16, f2u(s->mac.v));
		wr16(q + 20, e->fpos[n]);
		wr16(q + 22, s->fref);
		wr16(q + 24, s->ftouch);
		q[26] = e->pad.dep[n]; /* the punch depth: 0 = never set (older jams) */
		memcpy(b + 80 + 48 * n, s->ch, 48);
	}
	wr32(b + 72, e->bpm);
	b[76] = (uint8_t)lead;
	b[77] = 1;  /* the loop is off (a quiet start) */
	b[78] = 15; /* every lane */
	for (int i = 0; i < ENG_LANES; i++) {
		memcpy(b + 272 + ENG_LANE_REC * i, e->lane[i].rec, ENG_LANE_REC);
	}
	wr64(b + JST_EXT, (uint64_t)e->M);
	wr64(b + JST_EXT + 8, (uint64_t)e->g0_q);
	wr64(b + JST_EXT + 16, e->beat_q);
	wr32(b + JST_EXT + 24, e->blk);
	wr32(b + JST_EXT + 28, e->tap_bpm);
	wr32(b + JST_EXT + 32, e->jam.seed);
	wr32(b + JST_EXT + 36, e->proj);
	wr16(b + JST_EXT + 40, (uint16_t)(e->capacity > 0xFFFFu ? 0xFFFFu : e->capacity));
	wr16(b + JST_EXT + 42, e->cue_idx);
	b[JST_EXT + 44] = e->mvol;
	b[JST_EXT + 45] = e->g0_k;
	b[JST_EXT + 46] = e->bpb;
	b[JST_EXT + 47] = (uint8_t)(e->playing | e->started << 1 | (e->jam.ar != 0) << 2 | e->ck.on << 3);
	b[JST_EXT + 48] = (uint8_t)e->ch.src;
	b[JST_EXT + 49] = e->cfg.pads; /* the pad and rocker settings: 0 = the defaults (older jams) */
	b[JST_EXT + 50] = (uint8_t)(e->cfg.rk_tap | e->cfg.rk_atap << 1 | e->cfg.ghold << 3 | e->cfg.gbars << 4 |
				    e->cfg.fn_brake << 6);
	/* the chord settings: 0 = steps, off, bend (older jams) */
	b[JST_EXT + 51] = (uint8_t)(e->cfg.ch_wide | e->cfg.ch_cut << 1 | e->cfg.ch_f3 << 2);
	b[500] = (uint8_t)(e->spd_i + SPD_N + 1); /* the song speed's step (0: an older jam, x 1) */
	wr32(b + 501, e->spd_base); /* and the tempo it scales */
	wr32(b + 508, eng_crc32(b, 508));
}

/* Nothing in flight a start state does not hold: no key down, no transition, roll, pending
 * action, loop, tape, repeat, tempo glide, draw, chord or granular move.
 */
static bool jam_quiet(const struct eng *e)
{
	if (e->keys || e->snb.st || e->snb.at || e->ctx != C_HOME || e->npend || e->roll != ROLL_OFF || e->tape != TAPE_OFF ||
	    e->brp.slot >= 0 || e->loop_on || e->bpm_steps || e->draw.on ||
	    e->bk.cur || e->bk.to >= 0 || e->bk.want || e->bk.sc || e->bk.v[0] || e->bk.v[2] || e->bk.v[3] ||
	    e->gr.in || e->gr.hold || e->gr.lp || e->scn.fire || e->ch.on || e->ch.armed || e->mixdir || e->gl.st || e->gcut) {
		return false;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (e->slot[n].vb >= 0) {
			return false;
		}
	}
	return true;
}

/* The RNG streams from the jam seed: every consumer as eng_init seeds it (the replay's fresh
 * engine does exactly that), the lanes' random steps drawn again.
 */
static void jam_reseed(struct eng *e, uint32_t seed)
{
	e->cfg.seed = seed;
	e->ch.arng = seed ^ 0x6A09E667u;
	e->ch.dsp.rng = seed ^ 0xBB67AE85u ? seed ^ 0xBB67AE85u : 1u;
	e->grain.rng = seed ^ 0x27D4EB2Fu;
	for (int a = 0; a < ENG_ACTS; a++) {
		e->rng[a] = seed ^ 0x9E3779B9u * (uint32_t)(a + 1);
	}
	e->color[0].rng = 0x9E3779B9u; /* as a latch seeds them */
	e->color[1].rng = 0x7F4A7C15u;
	for (int i = 0; i < ENG_LANES; i++) {
		struct eng_lane *L = &e->lane[i];

		L->rng = seed ^ 0x85EBCA77u * (uint32_t)(i + 7);
		L->ra = rnd01(&L->rng);
		L->rb = rnd01(&L->rng);
	}
}

static void jam_start(struct eng *e)
{
	struct eng_jam *J = &e->jam;
	uint32_t s = e->blk * 0x9E3779B9u ^ (uint32_t)e->M ^ e->cfg.seed;

	J->seed = s ? s : 1u;
	e->thawn = 0; /* a start state holds no rail freeze (the recall zeroes it): reads are moves */
	memset(e->thaw_left, 0, sizeof(e->thaw_left));
	jam_capture(e, J->blk);
	jam_reseed(e, J->seed);
	J->blk0 = e->blk;
	J->at = J->last = 0;
	J->lost = 0;
	e->line.w = e->line.fill = 0; /* (a wash's line: gone, as in the replay's recall) */
	gr_reset(e);                  /* the granular mode's faders and its window too */
	if (e->cfg.pads == ENG_PAD_GRAIN) {
		fx_grain_reset(&e->grain);
	}
	memset(J->fv, 0xFF, sizeof(J->fv));
	atomic_store_explicit(&J->head, 0, memory_order_relaxed);
	atomic_store_explicit(&J->tail, 0, memory_order_relaxed);
	J->done = false;
	J->lplay = e->blk; /* the start: all 8 on 300 ms */
	if (J->ar) { /* the master record starts with this block's output */
		J->enc = (struct adpcm_enc){0};
		J->askip = false;
		J->agap = 0;
		J->adrop = 0;
		atomic_store_explicit(&J->ahead, 0, memory_order_relaxed);
		atomic_store_explicit(&J->atail, 0, memory_order_relaxed);
		J->ar = 2;
	}
	atomic_thread_fence(memory_order_release);
	J->mode = ENG_JAM_REC;
	J->gen++;
	jam_wake(e);
}

static void jam_toggle(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	switch (J->mode) {
	case ENG_JAM_IDLE:
		if (!J->room || !J->blk) {
			nack(e, ENG_NK_FULL); /* no pool, or it is full */
			return;
		}
		if (e->cfg.mrec) { /* the master record is admitted like a latch */
			if (bk_busy(e)) {
				return;
			}
			J->ar = 1;
			bool free2 = e->voice[ENG_VOICES - 2].tl < 0 && e->voice[ENG_VOICES - 1].tl < 0;
			bool rd = admit(e, -1, false, 0);

			if (!free2 || !rd || !cpu_ok(e)) {
				J->ar = 0;
				e->refusals++;
				nack(e, !free2 ? ENG_NK_VOICE : !rd ? ENG_NK_READ : ENG_NK_CPU);
				return;
			}
		}
		J->mode = ENG_JAM_ARMED;
		J->bar = e->playing && e->beat_q ? next_point(e, e->M, true) : INT64_MIN;
		return;
	case ENG_JAM_ARMED:
		J->mode = ENG_JAM_IDLE;
		J->ar = 0;
		return;
	case ENG_JAM_REC:
		jam_out(e, ENG_JE_END, NULL, 0);
		mrec_end(e);
		J->mode = ENG_JAM_RECEND;
		jam_wake(e);
		return;
	case ENG_JAM_RECEND:
		if (!J->od) { /* (an overdub's end lets its keys go: a tap among them, not a gesture) */
			nack(e, ENG_NK_FULL); /* the last one is still being saved */
		}
		return;
	case ENG_JAM_PLAY:
		if (J->od && J->taken >> ENG_PLAY & 1u) {
			jam_end(e); /* the hand's tap (its Play: the log's is dropped) ends the pass */
		}
		return;
	default:
		return; /* a replayed gesture: the log's end stops it, not this */
	}
}

/* A take that cannot go on: idle (an overdub's arm and reserve let go too), the nack. */
static void jam_fail(struct eng *e)
{
	e->jam.mode = ENG_JAM_IDLE;
	jam_st0_hold(e, false);
	e->jam.od = 0;
	e->jam.ar = 0;
	nack(e, ENG_NK_SONG);
}

/* The cued item is a jam whose start state and songs are read: take it (a recall). Playing
 * on a grid, the take lands on the next bar (want 2, jam_want): the mix plays on until then.
 */
static bool jam_take(struct eng *e, bool now)
{
	struct eng_jam *J = &e->jam;
	const struct eng_scene *c = &e->scn;
	uint16_t i = e->cue_idx;

	if ((J->mode != ENG_JAM_IDLE && J->mode != ENG_JAM_ARMED) || !e->nitems ||
	    e->items[i].kind != ENG_IT_JAM || c->st != 2 || c->item != i) {
		return false;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (c->s[n].tl == -2 || (c->s[n].blocks && c->s[n].tl < 0)) {
			return false; /* loading, or a song of it is gone */
		}
	}
	if (!now && J->want == 2) {
		return true; /* already waiting for its bar */
	}
	if (!now && e->playing && e->beat_q) {
		J->bar = next_point(e, e->M, true);
		J->want = 2;
		return true;
	}
	J->want = 0;
	/* armed: an overdub (with the master record when the arm admitted it) */
	J->od = J->mode == ENG_JAM_ARMED ? (uint8_t)(1 + (J->ar != 0)) : 0;
	J->lba = e->items[i].lba;
	J->blocks = e->items[i].blocks;
	J->item = i;
	J->at = 0;
	J->mode = ENG_JAM_LOAD;
	transport(e, false); /* fades out while its start state is read */
	return true;
}

/* A take's recall (rbuf[0] = the start state): a fresh engine (everything from tl on but the
 * read buffer; cfg, the set list and the set's values kept), the songs added again from the
 * scene's timelines (saved in rbuf[1-4]), positions, volumes, macros, chains, lanes, clock.
 */
static void jam_recall(struct eng *e)
{
	struct eng_jam *J = &e->jam;
	const uint8_t *b = e->rbuf[0];
	unsigned have = 0;

	if (memcmp(b, ENG_JST_MAGIC, 8) || rd32(b + 508) != eng_crc32(b, 508)) {
		jam_fail(e);
		return;
	}
	_Static_assert(sizeof(struct eng_song) <= 512, "a song in a read block");
	for (int n = 0; n < ENG_SLOTS; n++) {
		int j = e->scn.item == J->item && e->scn.st == 2 ? e->scn.s[n].tl : -1;

		if (j >= 0 && rd32(b + 8 + 16 * n + 8)) {
			memcpy(e->rbuf[1 + n], &e->tl[j].song, sizeof(struct eng_song));
			have |= 1u << n;
		} else if (rd32(b + 8 + 16 * n + 8)) {
			jam_fail(e); /* the scene moved on meanwhile */
			return;
		}
	}
	/* recorded with the master record (or an overdub): its reserve; an overdub holds it */
	J->ar = J->od ? 1u : b[JST_EXT + 47] >> 2 & 1u;
	struct eng_cfg cfg = e->cfg;
	const struct eng_item *items = e->items;
	uint16_t nitems = e->nitems;
	uint32_t proj = e->proj, set_id = e->set_id, dseq = e->draw.seq;
	float trr = e->tr_ratio, trf = e->tr_floor;
	uint32_t st[9] = {e->underruns, e->read_errors, e->reads, e->nacks, e->switches,
			  e->cpu_fades, e->fires, e->refusals, e->draw.drawn};

	e->cfg.seed = rd32(b + JST_EXT + 32);
	cfg.seed = e->cfg.seed;
	live_drop(e); /* a jam does not hold live input yet */
	memset((uint8_t *)e + offsetof(struct eng, tl), 0,
	       offsetof(struct eng, rbuf) - offsetof(struct eng, tl));
	memset((uint8_t *)e + offsetof(struct eng, rbuf) + sizeof(e->rbuf), 0,
	       sizeof(*e) - offsetof(struct eng, rbuf) - sizeof(e->rbuf));
	init_state(e);
	e->cfg = cfg; /* the set's settings (init's default lanes reset them) */
	e->items = items;
	e->nitems = nitems;
	e->proj = rd32(b + JST_EXT + 36) ? rd32(b + JST_EXT + 36) : proj;
	e->set_id = set_id;
	e->tr_ratio = trr;
	e->tr_floor = trf;
	e->draw.seq = dseq;
	e->underruns = st[0];
	e->read_errors = st[1];
	e->reads = st[2];
	e->nacks = st[3];
	e->switches = st[4];
	e->cpu_fades = st[5];
	e->fires = st[6];
	e->refusals = st[7];
	e->capacity = rd16(b + JST_EXT + 40) ? rd16(b + JST_EXT + 40) : e->capacity;
	e->mvol = b[JST_EXT + 44] <= MVOL_STEPS ? b[JST_EXT + 44] : e->mvol;
	e->master.v = e->master.tgt = (float)e->mvol / MVOL_STEPS;
	e->tap_bpm = rd32(b + JST_EXT + 28);
	e->M = (int64_t)rd64(b + JST_EXT);
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		const uint8_t *p = b + 8 + 16 * n, *q = b + JST_SLOT + 28 * n;

		s->rev = p[13] & JF_REV;
		s->half = p[13] & JF_HALF;
		s->cut = !(have >> n & 1u) || p[13] & JF_CUT;
		if (have >> n & 1u) {
			/* rbuf is a byte buffer (no struct alignment): copied, never cast */
			const uint8_t *song = e->rbuf[1 + n];
			uint32_t lba;

			memcpy(&lba, song + offsetof(struct eng_song, lba), sizeof(lba));
			int j = tl_find(e, lba);

			j = j >= 0 ? j : tl_add(e, song);
			if (j >= 0) {
				struct eng_tl *t = &e->tl[j];

				t->bstep = 0; /* (the song's frame: on the speed's tracks below) */
				t->S = (int64_t)rd64(q);
				t->sfrac = rd32(q + 8);
				t->run = true;
				t->run_at = e->M;
				s->va = (int8_t)voice_alloc(e, n, j, p[12] & 3u);
				if (s->va >= 0) {
					e->voice[s->va].frac = t->sfrac;
				}
				s->mtl = (int8_t)j;
				s->mstem = p[12] & 3u;
				chain_load(e, n, b + 80 + 48 * n);
			}
		}
		s->vol.v = s->vol.tgt = u2f(rd32(q + 12));
		s->mac.v = s->mac.tgt = u2f(rd32(q + 16));
		e->fpos[n] = rd16(q + 20);
		s->fref = rd16(q + 22);
		s->ftouch = rd16(q + 24);
		e->pad.dep[n] = q[26];
		s->scale = false;
		s->wait = p[13] & JF_WAIT;
	}
	if (b[76] < ENG_SLOTS && e->slot[b[76]].va >= 0) {
		set_lead(e, e->voice[e->slot[b[76]].va].tl, false);
	}
	if (rd32(b + 72)) {
		e->bpm = e->bpm_tgt = rd32(b + 72);
		e->bpm_steps = 0;
		retempo(e);
	}
	e->beat_q = rd64(b + JST_EXT + 16);
	e->g0_q = (int64_t)rd64(b + JST_EXT + 8);
	e->g0_k = b[JST_EXT + 45];
	e->bpb = b[JST_EXT + 46] ? b[JST_EXT + 46] : 4;
	e->started = b[JST_EXT + 47] >> 1 & 1u;
	e->ck.on = b[JST_EXT + 47] >> 3 & 1u; /* a MIDI clock held the master: its taps nacked */
	J->run = b[JST_EXT + 47] & 1u;
	for (int i = 0; i < ENG_LANES; i++) {
		lane_load(e, i, b + 272 + ENG_LANE_REC * i);
	}
	e->draw.drawn = (uint8_t)st[8];
	e->ch.src = (int8_t)b[JST_EXT + 48];
	e->cfg.pads = b[JST_EXT + 49] <= ENG_PAD_GRAIN ? b[JST_EXT + 49] : ENG_PAD_CHORDS;
	movers_set(e); /* the set's: free-running on the block count, which is the take's (blk0) */
	e->cfg.rk_tap = b[JST_EXT + 50] & 1u;
	e->cfg.fn_brake = b[JST_EXT + 50] >> 6 & 1u;
	e->spd_i = b[500] && b[500] <= 2 * SPD_N + 1 ? (int8_t)(b[500] - SPD_N - 1) : 0;
	e->spd_base = rd32(b + 501);
	e->spd_turn = true; /* the songs on the tracks they have for the step */
	spd_land(e);
	retempo(e);
	for (int n = 0; n < ENG_SLOTS; n++) { /* a slot reversed at the jam's start: its loop from the song's place there */
		struct eng_slot *s = &e->slot[n];
		struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

		if (s->rev && v && !rev_loop(e, v, (int64_t)((uint64_t)e->tl[v->tl].S << 32) + tl_frac(&e->tl[v->tl]))) {
			s->rev = false; /* under a bar in: forward */
			v->dir = 1;
		}
	}
	e->cfg.ch_wide = b[JST_EXT + 51] & 1u;
	e->cfg.ch_cut = b[JST_EXT + 51] >> 1 & 1u;
	e->cfg.ch_f3 = b[JST_EXT + 51] >> 2 & 1u;
	e->cfg.ghold = b[JST_EXT + 50] >> 3 & 1u;
	e->cfg.gbars = (uint8_t)((b[JST_EXT + 50] >> 4 & 3u) % 3u);
	e->cfg.rk_atap = (uint8_t)((b[JST_EXT + 50] >> 1 & 3u) <= ENG_RA_OCT ? b[JST_EXT + 50] >> 1 & 3u : 0u);
	uint16_t cue = rd16(b + JST_EXT + 42);

	if (cue < e->nitems) { /* the cue as it was: its header (or scene) read again */
		e->cue_idx = cue;
		if (e->items[cue].kind == ENG_IT_SONG) {
			int j = tl_find(e, e->items[cue].lba);

			e->cue = (int8_t)j;
			e->hdr_want = j >= 0 ? -1 : cue;
		} else if (e->items[cue].kind != ENG_IT_NONE) {
			e->scn = (struct eng_scene){.item = (int16_t)cue, .st = 1};
		}
	}
	update_mutes(e);
	J->blk0 = rd32(b + JST_EXT + 24);
	J->at = J->last = 0;
	J->ck = J->ck_bad = J->first_bad = J->late = J->snap_bad = 0;
	memset(J->fv, 0xFF, sizeof(J->fv));
	J->lkeys = 0;
	J->eof = J->again = false;
	J->taken = 0;
	J->lp = J->aim = 0;
	J->hvol = 0;
	if (e->cfg.jam_loop && !J->od) {
		jam_st0_hold(e, true);
		memcpy(JAM_ST0(e), b, 512); /* (the read buffer goes to the songs: the loop point's copy) */
		for (int n = 0; n < ENG_SLOTS; n++) { /* ... with the songs where this card has them (jam_loops) */
			if (e->slot[n].va >= 0) {
				wr32(JAM_ST0(e) + 8 + 16 * n + 4, e->tl[e->voice[e->slot[n].va].tl].song.lba);
			}
		}
	}
	atomic_store_explicit(&J->head, 0, memory_order_relaxed);
	atomic_store_explicit(&J->tail, 0, memory_order_relaxed);
	J->lplay = e->blk; /* the fill's start */
	if (J->od) { /* the new jam's start state: this one, under the reserve; its ring empty */
		uint8_t *o = eng_jam_odblk(e);

		memcpy(o, b, 512);
		o[JST_EXT + 47] |= 4u;
		wr32(o + 508, eng_crc32(o, 508));
		J->wlast = 0;
		J->taken = 0;
		J->lost = 0;
		atomic_store_explicit(&J->oh, 0, memory_order_relaxed);
		atomic_store_explicit(&J->ot, 0, memory_order_relaxed);
	}
	atomic_thread_fence(memory_order_release);
	J->mode = ENG_JAM_FILL;
	J->gen++;
	jam_wake(e);
}

/* The replay ends (its end event, the log's end, Function + Play tap): keys let go, stopped. */
static void jam_end(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	if (J->od) { /* an overdub: the new jam ends here, saved (RECEND) before anything else */
		jam_out(e, ENG_JE_END, NULL, 0);
		mrec_end(e);
		J->ar = 1; /* voices 7-8 stay out until the app has written their blocks */
		J->mode = ENG_JAM_RECEND;
		jam_wake(e);
	}
	e->snb.at = 0; /* a tap the log ended on: not a tap of the hand */
	for (int k = 0; k < ENG_KEYS; k++) {
		if (e->keys >> k & 1u) {
			on_key(e, k, false);
		}
	}
	J->lp = 0;
	jam_st0_hold(e, false);
	if (!J->od) {
		J->mode = ENG_JAM_IDLE;
		J->ar = 0; /* the recording's reserve ends with its replay */
	}
	transport(e, false);
	layer_home(e); /* the faders wait for a move: the log's values hold until then */
}

static unsigned jam_avail(const struct eng *e)
{
	return atomic_load_explicit(&e->jam.head, memory_order_acquire) -
	       atomic_load_explicit(&e->jam.tail, memory_order_relaxed);
}

static uint8_t jam_byte(const struct eng *e, unsigned i)
{
	return e->jam.ring[(atomic_load_explicit(&e->jam.tail, memory_order_relaxed) + i) %
			   ENG_JAM_RING];
}

/* uleb128 at byte i of the ring (avail bytes): its length, 0 = incomplete, -1 = bad. */
static int jam_uleb(const struct eng *e, unsigned i, unsigned avail, uint32_t *v)
{
	*v = 0;
	for (int n = 0; n < 5; n++) {
		if (i + (unsigned)n >= avail) {
			return 0;
		}
		uint8_t c = jam_byte(e, i + (unsigned)n);

		*v |= (uint32_t)(c & 0x7Fu) << (7 * n);
		if (!(c & 0x80u)) {
			return n + 1;
		}
	}
	return -1;
}

/* A key's snap offset: snapped block - press block (0: none). */
static uint32_t jam_snapz(const struct eng *e)
{
	if (e->jam.snap == INT64_MIN) {
		return 0;
	}
	int32_t o = (int32_t)floordiv(e->jam.snap - e->M, ENG_BLOCK);

	return (uint32_t)o << 1 ^ (uint32_t)(o >> 31);
}

/* ---- the replay's loop (engine.h: Jams; cfg.jam_loop) ---- */

/* The start state's song speed step. */
static int jam_spd0(const struct eng *e)
{
	uint8_t s = JAM_ST0(e)[500];

	return s && s <= 2 * SPD_N + 1 ? s - SPD_N - 1 : 0;
}

/* Slot n's song place in the start state, in frames of its timeline's track now (Q32.32: on a
 * baked speed's tracks as the recall's turn puts it there).
 */
static int64_t jam_s0(const struct eng *e, const struct eng_tl *t, int n)
{
	const uint8_t *q = JAM_ST0(e) + JST_SLOT + 28 * n;
	int64_t p = (int64_t)(rd64(q) << 32) + rd32(q + 8);

	return t->bstep ? q_scale(p, spd_tab[SPD_N], spd_tab[t->bstep + SPD_N]) : p;
}

/* A loop the hand holds over the loop point (its Play's, or the layer's bar loop under its
 * Function) stays, and its songs stay in it.
 */
static bool jam_lp_keep(const struct eng *e)
{
	return e->loop_on && (e->jam.taken >> (e->gr.lp ? ENG_FN : ENG_PLAY) & 1u);
}

/* The loop point is near: the replay is past its end event, or the app has the whole log in the
 * ring (its end is in hand, before it is played: the start places are read from here, so a take
 * ended just before a bar line still loops on it) and the take can loop as it stands, on the song
 * speed's step it began on.
 */
static bool jam_loops(const struct eng *e);
static int jam_spd0(const struct eng *e);

static bool jam_lp_near(const struct eng *e)
{
	const struct eng_jam *J = &e->jam;

	if (J->mode != ENG_JAM_PLAY || !e->cfg.jam_loop) {
		return false;
	}
	return J->lp & 1u ||
	       (J->eof && !J->again && jam_loops(e) && (J->taken & ROCKER || e->spd_i == jam_spd0(e)));
}

/* ... voice n goes to the start state's place at the loop point
 * (*f: the frame on its track, *dir: its way from there). Not a slot the hand turned or slowed
 * with its Track key (off its timeline: it stays where it is), a voice in the wash's freeze (it
 * fades back into the song by itself), in the hand's loop or under the hand's brake; and not
 * while a song speed's step is on its way (the place is on the tracks it lands on).
 */
static bool jam_lp_voice(const struct eng *e, int n, int64_t *f, int *dir)
{
	const struct eng_jam *J = &e->jam;
	const struct eng_voice *v = &e->voice[n];

	if (!jam_lp_near(e) || e->bpm_steps || v->tl < 0 || !v->frames || v->hold || v->bk & BK_FROZEN ||
	    v->stem >= ENG_SLOTS || e->slot[v->slot].va != n ||
	    (v->det && J->taken & (ROCKER | 1u << ENG_FN))) {
		return false;
	}
	const struct eng_slot *s = &e->slot[v->slot];
	const uint8_t *p = JAM_ST0(e) + 8 + 16 * v->slot;
	bool hand = J->taken >> v->slot & 1u;
	bool rev = hand ? s->rev : p[13] & JF_REV, half = hand ? s->half : p[13] & JF_HALF;

	if ((hand && (rev || half)) || (jam_lp_keep(e) && e->tl[v->tl].lp)) {
		return false;
	}
	int64_t at = jam_s0(e, &e->tl[v->tl], v->slot);

	/* (a take ended in the late window: the place as far into the take as the loop comes past the line) */
	at += (int64_t)(e->tl[v->tl].inc_q * (uint64_t)(J->aim * ENG_BLOCK));
	*f = at >> 32;
	*dir = rev && rev_len(e, v, at) ? -1 : 1; /* (reversed: its loop from there, if it has a bar: jam_loop) */
	return true;
}

/* ... the blocks it plays from there, read ahead of the loop point beside its path (hint), as a
 * song speed's step reads its new track.
 */
static int jam_lp_path(const struct eng *e, int n, int32_t *pb)
{
	const struct eng_voice *v = &e->voice[n];
	int64_t f, fpb = (int64_t)ENG_FPB << v->sh;
	int dir, cnt = 0;

	if (!jam_lp_voice(e, n, &f, &dir)) {
		return 0;
	}
	f -= dir * SPD_LEAD; /* (the frames before it that its interpolator reads) */
	int64_t blk = (f > 0 ? f : 0) / fpb;

	for (int k = 0; k < SPD_AHEAD; k++, blk += dir) {
		if (blk >= 0 && blk * fpb < (int64_t)v->frames) {
			pb[cnt++] = (int32_t)blk;
		}
	}
	return cnt;
}

static bool jam_lp_ready(const struct eng *e)
{
	int32_t pb[SPD_AHEAD];

	for (int n = 0; n < ENG_VOICES; n++) {
		const struct eng_voice *v = &e->voice[n];

		for (int k = jam_lp_path(e, n, pb); k--;) {
			int c = cache_slot(v, pb[k]);

			if (c < 0 || v->st[c] != ST_READY) {
				return false;
			}
		}
	}
	return true;
}

/* The take can loop: recorded playing on a grid with no MIDI clock, and playing now, every slot
 * on the song and stem it began with and nothing switching, no tempo tapped, and the tempo the
 * one it began at (once the song speed is back on its step). A song changed, a tapped tempo, a
 * clock, stopped: it plays once. A rocker the hand has: the tempo is the hand's.
 */
static bool jam_loops(const struct eng *e)
{
	const struct eng_jam *J = &e->jam;
	const uint8_t *b = JAM_ST0(e);
	int s0 = jam_spd0(e);
	uint32_t tgt = e->bpm_steps ? e->bpm_tgt : e->bpm;
	uint32_t back = e->spd_i == s0 ? tgt
			: s0 ? (uint32_t)((uint64_t)e->spd_base * spd_tab[s0 + SPD_N] >> 16) : e->spd_base;

	if (!e->cfg.jam_loop || J->od || !J->run || !e->playing || !e->beat_q || e->ck.on ||
	    e->tap_bpm != rd32(b + JST_EXT + 28) || (!(J->taken & ROCKER) && back != rd32(b + 72))) {
		return false;
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *s = &e->slot[n];
		const uint8_t *p = b + 8 + 16 * n;
		const struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;

		if (s->vb >= 0 || !v != !rd32(p + 8)) {
			return false;
		}
		if (v && (v->hold || v->tl < 0 || e->tl[v->tl].song.lba != rd32(p + 4) || v->stem != (p[12] & 3u))) {
			return false;
		}
	}
	return true;
}

/* The wash and the granular layer as a start state holds them: every amount at its bottom, the
 * first scenes, the layer not latched, no action on. What the hand has stays: a fader's amount
 * (fader 2: the wash's level), a Track key's scene or action.
 */
static void jam_lp_layer(struct eng *e)
{
	static const uint8_t def[4] = {255, 0, 128, 0}; /* (gr_reset's) */
	unsigned tk = e->jam.taken;

	if (e->gr.layer) {
		gr_latch(e, false);
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (tk >> (10 + n) & 1u) {
			continue;
		}
		e->gr.v[n] = def[n];
		e->bk.v[n] = e->bk.gt[n] = 0;
		e->slot[n].mwait = true; /* the layer's fader waits for a move again */
		e->slot[n].mref = e->fpos[n];
	}
	e->gr.act &= (uint8_t)tk;
	e->gr.lat &= (uint8_t)tk;
	e->gr.wait = true;
	if (!bk_n(e)) {
		if (e->gr.in && !(tk >> 11 & 1u)) {
			gr_out(e, false);
		}
		gr_apply(e);
		return;
	}
	bk_unfreeze(e);
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (!(tk >> n & 1u)) {
			bk_scene(e, n, false);
		}
	}
	e->bk.lift = 0;
	e->bk.pick = e->bk.ref = e->bk.t2 = false;
	if (tk >> 11 & 1u) {
		bk_apply(e);
		return;
	}
	e->bk.want = 1; /* (bk_apply: a change, as the lift's) */
	bk_apply(e);
	e->bk.at = e->blk - BK_GLIDE;
	e->bk.len = 0;
}

/* The loop point: the start state put back in place, with no fresh engine. The log's keys let
 * go (the hand's stay down), what they leave in flight ends as a stop ends it, then the clock,
 * the songs' places, the slots, the lanes, the layer and the RNG as the take began with them.
 * The block count runs on (the timers of the keys the hand holds count on it), and so do the
 * effects, the grains and the rings. What the hand took is left alone (engine.h: Jams).
 */
static void jam_loop(struct eng *e)
{
	struct eng_jam *J = &e->jam;
	const uint8_t *b = JAM_ST0(e);
	unsigned tk = J->taken;
	bool fn = tk >> ENG_FN & 1u, rk = tk & ROCKER;
	/* (late: blocks after the bar line, a take ended in the late window: the start, as far on) */
	int late = J->aim;
	int64_t m0 = (int64_t)rd64(b + JST_EXT) + (int64_t)late * ENG_BLOCK;

	e->snb.at = 0;
	if (!fn && e->snb.st && !jam_lp_keep(e)) {
		/* the log's snap-back hold: over, as when stopped; what the hand has goes back to where it is */
		for (int n = 0; n < ENG_SLOTS; n++) {
			const struct eng_slot *s = &e->slot[n];
			uint8_t bit = (uint8_t)(1u << n);

			if (tk & bit) {
				e->snb.cut = (uint8_t)((e->snb.cut & ~bit) | s->cut << n);
				e->snb.rev = (uint8_t)((e->snb.rev & ~bit) | s->rev << n);
				e->snb.half = (uint8_t)((e->snb.half & ~bit) | s->half << n);
			}
			if (tk >> (10 + n) & 1u) {
				e->snb.vol[n] = (uint16_t)(clampf(s->vol.tgt, 0.0f, 1.0f) * 65535.0f + 0.5f);
			}
		}
		sb_restore(e);
	}
	for (int k = 0; k < ENG_KEYS; k++) {
		if ((e->keys & ~tk) >> k & 1u) {
			on_key(e, k, false);
		}
	}
	e->thawn = 0; /* (no rail freeze in a start state: the log's fader reads are moves) */
	memset(e->thaw_left, 0, sizeof(e->thaw_left));
	if (!fn && !rk && e->tape != TAPE_OFF) {
		tape_land(e);
	}
	if (e->brp.slot >= 0) {
		br_rejoin(e);
	}
	if (!rk) {
		e->roll = ROLL_OFF;
	}
	if (!fn && e->gl.st) {
		gl_drop(e);
	}
	bool keep = jam_lp_keep(e);

	if (!keep) {
		unqueue(e, A_LOOP, -1);
		loop_off(e);
		if (e->gr.lp) {
			e->loop_e = e->pad.e0;
			e->gr.lp = e->gr.rel = false;
		}
	}
	/* the clock: the take's first frame; the grid with it (the hand's tempo: its bars, where they are) */
	grid_back(e, e->M - m0);
	if (rk) {
		e->g0_q -= (int64_t)((uint64_t)(e->M - m0) << 32);
	} else {
		e->g0_q = (int64_t)rd64(b + JST_EXT + 8);
		e->g0_k = b[JST_EXT + 45];
		e->bpb = b[JST_EXT + 46] ? b[JST_EXT + 46] : 4;
	}
	e->M = m0;
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];
		const uint8_t *p = b + 8 + 16 * n, *q = b + JST_SLOT + 28 * n;
		struct eng_voice *v = s->va >= 0 ? &e->voice[s->va] : NULL;
		struct eng_tl *t = v ? &e->tl[v->tl] : NULL;
		int64_t f;
		int dir;

		if (!(tk >> (10 + n) & 1u)) { /* its fader: the volume, the macro, where the fader was */
			ramp_to(&s->vol, u2f(rd32(q + 12)), ENG_BLOCK);
			ramp_to(&s->mac, u2f(rd32(q + 16)), ENG_BLOCK);
			e->fpos[n] = rd16(q + 20);
			s->fref = rd16(q + 22);
			s->ftouch = rd16(q + 24);
			s->scale = s->glide = false;
			s->wait = p[13] & JF_WAIT;
		}
		/* the voice first (jam_lp_voice: with the slot as the pass left it), then its timeline */
		bool go = v && jam_lp_voice(e, s->va, &f, &dir);

		if (!(tk >> n & 1u)) { /* its Track key: the cut, the direction and speed, the punch depth */
			s->cut = !v || p[13] & JF_CUT;
			s->setup = s->prev = s->phalf = false;
			s->rev = p[13] & JF_REV;
			s->half = p[13] & JF_HALF;
			e->pad.dep[n] = q[26];
		}
		if (t && !(keep && t->lp)) {
			int64_t at = jam_s0(e, t, n) + (int64_t)(t->inc_q * (uint64_t)(late * ENG_BLOCK));

			t->S = at >> 32;
			t->sfrac = (uint32_t)at;
			t->run_at = m0;
		}
		if (go) {
			/* a slot the start state has reversed: its loop from the start place, as the recall's;
			 * under a bar in: forward. (A slot the hand reversed is not moved: it keeps its loop)
			 */
			bool rv = s->rev && rev_loop(e, v, (int64_t)((uint64_t)t->S << 32) + tl_frac(t));

			if (!rv) {
				v->rl = 0;
				s->rev = false;
			}
			v->rj = 0;
			v->dir = rv ? -1 : 1;
			v->fill = !reprime(e, v, t->S, tl_frac(t)); /* (not read after all: silent until its ring is full) */
		} else if (v && !(tk >> n & 1u)) {
			s->rev = v->rl && !v->rj; /* (not moved: reversed if it is in its loop) */
		}
	}
	if (!fn && e->cfg.pads == ENG_PAD_GRAIN) {
		jam_lp_layer(e);
	}
	for (int i = 0; i < ENG_LANES; i++) { /* the lanes from their first step; a draw of the pass undone */
		const uint8_t *r = b + 272 + ENG_LANE_REC * i;

		if (!e->draw.on && memcmp(e->lane[i].rec, r, ENG_LANE_REC)) {
			lane_load(e, i, r);
		}
		e->lane[i].k = INT64_MIN;
	}
	int mv = b[JST_EXT + 44] <= MVOL_STEPS ? b[JST_EXT + 44] + J->hvol : e->mvol;

	mv = mv < 0 ? 0 : mv > MVOL_STEPS ? MVOL_STEPS : mv;
	if (mv != e->mvol) { /* the master volume the log moved: back, with the hand's steps */
		e->mvol = (uint8_t)mv;
		ramp_to(&e->master, (float)mv / MVOL_STEPS, ENG_BLOCK);
	}
	uint16_t cue = rd16(b + JST_EXT + 42);

	if (cue < e->nitems && cue != e->cue_idx) { /* the cue the log moved: as the recall cues it */
		e->cue_idx = cue;
		if (e->items[cue].kind == ENG_IT_SONG) {
			int j = tl_find(e, e->items[cue].lba);

			e->cue = (int8_t)j;
			e->hdr_want = j >= 0 ? -1 : cue;
		} else if (e->items[cue].kind != ENG_IT_NONE) {
			e->scn = (struct eng_scene){.item = (int16_t)cue, .st = 1};
		}
	}
	update_mutes(e);
	jam_reseed(e, rd32(b + JST_EXT + 32));
	J->at = (uint32_t)late; /* (its first events: at once) */
	J->last = 0;
	memset(J->fv, 0xFF, sizeof(J->fv));
	J->lp = 2;
}

/* The replay ends where the take can no longer loop (a song the hand mixed in): nothing stops,
 * nothing flashes. The log's keys let go, the faders it moved wait for a move, and every control
 * is the hand's.
 */
static void jam_let_go(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	e->snb.at = 0;
	for (int k = 0; k < ENG_KEYS; k++) {
		if ((e->keys & ~J->taken) >> k & 1u) {
			on_key(e, k, false);
		}
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		if (!(J->taken >> (10 + n) & 1u)) {
			e->slot[n].wait = true;
			e->slot[n].glide = false;
			e->slot[n].fref = e->fpos[n];
		}
	}
	J->lp = 0;
	J->mode = ENG_JAM_IDLE;
	J->ar = 0;
	jam_st0_hold(e, false);
}

/* Past the end event, at a block start: the loop point is the first block on or after a bar
 * line where the song speed's step has landed, the app has the log in again and every voice's
 * start place is read; else the next bar line. A take ended inside the late window after a line
 * ends on that line: the loop as soon as it can, as far into the take as the line is past (not
 * within 50 ms more: the next line). Stopped meanwhile: no bar comes, the replay ends as a replay
 * does. No longer a take that loops (a song the hand mixed in): it ends, and the music plays on.
 */
static void jam_lp_wait(struct eng *e)
{
	struct eng_jam *J = &e->jam;
	bool rk = J->taken & ROCKER;
	int64_t d = e->M - bar_at(e, e->M);

	if (!e->playing) {
		jam_end(e);
		return;
	}
	if (J->lp & 4u && d / ENG_BLOCK > J->aim) {
		/* the place it aims at is read first (a read for each voice): 40 ms on from here, and the
		 * next pass aims there from its start, so every pass is as long. Too far past the line for
		 * that: the next line
		 */
		int64_t aim = d / ENG_BLOCK + ENG_MS(40);

		J->aim = 0;
		if (aim * ENG_BLOCK > (int64_t)e->cfg.late_ms * 48 + ENG_MS(50) * ENG_BLOCK) {
			J->lp = 1;
		} else {
			J->aim = (uint8_t)aim;
		}
	}
	if (e->bpm_steps || d / ENG_BLOCK != J->aim) {
		return;
	}
	if (!jam_loops(e) || (!rk && (e->spd_i != jam_spd0(e) || e->bpm != rd32(JAM_ST0(e) + 72)))) {
		if (J->taken) {
			jam_let_go(e);
		} else {
			jam_end(e);
		}
		return;
	}
	if (J->again || (!J->eof && jam_avail(e) < ENG_JAM_RING / 2) || !jam_lp_ready(e)) {
		return; /* a bar later */
	}
	jam_loop(e);
}

/* The replay at a block start: every logged event due now, in order. */
static void jam_play(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	for (; !(J->lp & 1u);) { /* (past its end event: nothing until the loop point) */
		unsigned av = jam_avail(e);
		uint32_t d, x = 0;
		int a = jam_uleb(e, 0, av, &d), np = 0;
		uint8_t code = a > 0 && (unsigned)a < av ? jam_byte(e, (unsigned)a) : 0;

		if (a > 0 && (unsigned)a < av) {
			np = code < ENG_JE_FDELTA ? jam_uleb(e, (unsigned)a + 1, av, &x)
			     : code > ENG_JE_XPORT ? -1
			     : code == ENG_JE_TEMPO ? 4
			     : code == ENG_JE_XPORT ? 5
			     : code == ENG_JE_CPU || code == ENG_JE_NACK || code == ENG_JE_END ? 0
			     : code < ENG_JE_FABS || code == ENG_JE_UNDER ? 1
									 : 2;
			np = np > 0 && (unsigned)(a + 1 + np) > av ? -2 : np;
			np = code < ENG_JE_FDELTA && np == 0 ? -2 : np;
		}
		if (a < 0 || np == -1) {
			jam_end(e); /* garbled: stop where it is */
			return;
		}
		if (a == 0 || (unsigned)a >= av || np == -2) { /* incomplete: the rest is on its way */
			if (J->eof) {
				jam_end(e); /* the log's end (a jam recovered after a power cut has no end) */
			}
			return;
		}
		if (J->last + d > J->at) {
			return; /* not due yet */
		}
		J->late += J->last + d < J->at && !J->lp; /* (the checks: the first pass's) */
		uint8_t pay[5] = {0};

		for (int i = 0; code >= ENG_JE_FDELTA && i < np; i++) {
			pay[i] = jam_byte(e, (unsigned)a + 1 + (unsigned)i);
		}

		atomic_store_explicit(&J->tail,
				      atomic_load_explicit(&J->tail, memory_order_relaxed) +
					      (unsigned)(a + 1 + np),
				      memory_order_release);
		J->last += d;
		struct eng_ev ev = {0};

		if (code < ENG_JE_FDELTA) {
			if (J->taken >> (code >> 1) & 1u) {
				continue; /* an overdub: the hand has this key */
			}
			ev = (struct eng_ev){.type = ENG_EV_KEY, .a = code >> 1, .v = code & 1u};
			J->snap = INT64_MIN;
			apply(e, &ev);
			J->snap_bad += (code & 1u ? jam_snapz(e) : 0) != x && !J->lp; /* (a release's snap is not logged) */
			jam_log(e, &ev); /* an overdub's new log */
			continue;
		}
		if (code < ENG_JE_FABS) {
			int n = code - ENG_JE_FDELTA;

			J->fv[n] = (uint16_t)(J->fv[n] + (int8_t)pay[0]);
			ev = (struct eng_ev){.type = ENG_EV_FADER, .a = (uint8_t)n, .v = J->fv[n]};
		} else if (code < ENG_JE_RATE) {
			int n = code - ENG_JE_FABS;

			J->fv[n] = (uint16_t)(pay[0] | pay[1] << 8);
			ev = (struct eng_ev){.type = ENG_EV_FADER, .a = (uint8_t)n, .v = J->fv[n]};
		} else if (code == ENG_JE_RATE) {
			ev = (struct eng_ev){.type = ENG_EV_RATE, .v = (uint16_t)(pay[0] | pay[1] << 8)};
		} else if (code == ENG_JE_CPU) {
			ev = (struct eng_ev){.type = ENG_EV_CPU};
		} else if (code == ENG_JE_CK) {
			if (J->lp) {
				continue; /* a later pass: the hand may have a part in it */
			}
			J->ck++;
			if (jam_ck(e) != (uint16_t)(pay[0] | pay[1] << 8)) {
				J->first_bad = J->ck_bad++ ? J->first_bad : J->at;
			}
			continue;
		} else if (code == ENG_JE_END) {
			if (!jam_loops(e)) {
				if (e->cfg.jam_loop && !J->od && (J->lp || J->taken)) {
					jam_let_go(e); /* the hand is in it (a song mixed in): no stop */
				} else {
					jam_end(e);
				}
				return;
			}
			/* it loops: the mix plays on to the bar line; a song speed the pass leaves on another
			 * step goes back by the step's own rule (never refused: the take began there), and the
			 * app feeds the log again
			 */
			int64_t late = e->M - bar_at(e, e->M);

			/* (ended on a bar line, or inside the late window after it: the loop ends on that line) */
			J->lp = late >= ENG_BLOCK && late <= (int64_t)e->cfg.late_ms * 48 ? 5 : 1;
			if (J->lp == 1 || late / ENG_BLOCK > J->aim) {
				J->aim = 0; /* (not where the last pass ended: aimed again at the loop point) */
			}
			/* the tap that ended the take is no part of it: its Function and Play let go here (a
			 * Function the log holds for another reason too), so the bars' rest plays on the home layer
			 */
			e->snb.at = 0;
			for (int k = ENG_PLAY; k <= ENG_FN; k += ENG_FN - ENG_PLAY) {
				if (!(J->taken >> k & 1u) && (e->keys >> k & 1u || (k == ENG_FN && e->snb.st == 1))) {
					on_key(e, k, false);
				}
			}
			if (!(J->taken & ROCKER) && e->spd_i != jam_spd0(e)) {
				(void)speed_go(e, jam_spd0(e), true);
			}
			J->again = true;
			atomic_thread_fence(memory_order_release);
			jam_wake(e);
			return;
		} else if (code == ENG_JE_TEMPO) { /* the clock's outcomes: applied, never re-decided */
			ck_tempo(e, rd32(pay));
			continue;
		} else if (code == ENG_JE_XPORT) {
			ck_xport(e, pay[0], rd16(pay + 1), rd16(pay + 3));
			continue;
		} else {
			continue; /* outcomes: marks on the jam's timeline, not re-applied */
		}
		if (ev.type == ENG_EV_FADER && J->taken >> (10 + ev.a) & 1u) {
			continue; /* an overdub: the hand has this fader */
		}
		apply(e, &ev);
		jam_log(e, &ev);
	}
}

/* eng_jam_take's take, once its start state and songs are read (or it cannot be). */
static void jam_want(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	if (J->want == 2) { /* a take waiting for its bar (stopped meanwhile: now) */
		if ((!e->playing || !e->beat_q || e->M >= J->bar) && !jam_take(e, true)) {
			J->want = 0;
			nack(e, ENG_NK_SONG); /* the cue moved on, or a song went */
		}
		return;
	}
	if (J->want && (jam_take(e, false) || e->scn.st == 3 || e->scn.item != e->cue_idx)) {
		if (J->want == 2) {
			return; /* lands on the bar */
		}
		J->want = 0;
		if (J->mode != ENG_JAM_LOAD) {
			nack(e, ENG_NK_SONG); /* a bad start state */
		}
	}
}

/* Block start, before this block's inputs. */
static void jam_pre(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	switch (J->mode) {
	case ENG_JAM_ARMED:
		if (J->want) {
			jam_want(e); /* armed: the take is an overdub */
			return;
		}
		if (e->nitems && e->items[e->cue_idx].kind == ENG_IT_JAM) {
			return; /* a jam cued: the arm waits for its take (an overdub) */
		}
		if (!e->playing || !e->beat_q || e->M >= J->bar) {
			if (jam_quiet(e)) {
				jam_start(e);
			} else if (e->playing && e->beat_q) {
				J->bar = next_point(e, e->M, true); /* busy at the bar: the next one */
			}
		}
		return;
	case ENG_JAM_RECEND:
		if (J->done) {
			J->done = false;
			J->mode = ENG_JAM_IDLE;
			J->flash_saved = e->blk + ENG_MS(900);
			if (J->od) { /* its blocks are written: voices 7-8 free again */
				J->od = 0;
				J->ar = 0;
			}
		}
		return;
	case ENG_JAM_LOAD:
		if (J->at == 2) {
			jam_recall(e);
		} else if (J->at == 3) {
			jam_fail(e);
		}
		return;
	case ENG_JAM_FILL: {
		bool ok = J->eof || jam_avail(e) >= ENG_JAM_RING / 2;

		for (int n = 0; ok && n < ENG_VOICES; n++) {
			ok = e->voice[n].tl < 0 || e->voice[n].hold || ring_ready(e, n);
		}
		if (!ok && e->blk - J->lplay < JAM_FILL_MAX) {
			return;
		}
		e->blk = J->blk0; /* the clock as it was: block, output frames, the untouched timer */
		e->T = (uint64_t)J->blk0 * ENG_BLOCK;
		e->touched_at = J->blk0;
		J->lplay = J->blk0;
		if (J->run) {
			e->playing = true;
			e->tg.v = e->tg.tgt = 1.0f;
			e->tg.left = 0;
			if (e->port.playing) {
				e->port.playing(e->port.ctx, true);
			}
		}
		J->at = J->last = 0;
		if (J->od == 2) { /* an overdub with the master record: its audio from this block */
			J->enc = (struct adpcm_enc){0};
			J->askip = false;
			J->agap = 0;
			J->adrop = 0;
			atomic_store_explicit(&J->ahead, 0, memory_order_relaxed);
			atomic_store_explicit(&J->atail, 0, memory_order_relaxed);
			J->ar = 2;
		}
		atomic_thread_fence(memory_order_release);
		J->mode = ENG_JAM_PLAY;
		jam_play(e);
		return;
	}
	case ENG_JAM_PLAY:
		if (e->cfg.jam_loop && !J->od && pair_stop(e) && (J->lkeys & 12u) == 12u &&
		    e->blk - J->lpair >= STOP_BLOCKS) {
			jam_end(e); /* the vol pair held 1 s: the stop */
			return;
		}
		if (J->lp & 1u) {
			jam_lp_wait(e); /* the loop point, when this block is on it: then the log from its start */
		}
		if (J->mode == ENG_JAM_PLAY) {
			jam_play(e);
		}
		return;
	default:
		jam_want(e);
		return;
	}
}

/* Live input while a jam plays: vol + / - move the master, Function + Play tap stops; the
 * CPU guard still protects the audio (counted as a divergence); the rest is ignored.
 */
static void jam_live(struct eng *e, const struct eng_ev *ev)
{
	struct eng_jam *J = &e->jam;
	static const int8_t bit[ENG_KEYS] = {[ENG_FN] = 1, [ENG_PLAY] = 2, [ENG_VDN] = 4,
					     [ENG_VUP] = 8};

	if (ev->type == ENG_EV_CPU) {
		J->late++;
		apply(e, ev);
		return;
	}
	if (ev->type != ENG_EV_KEY || ev->a >= ENG_KEYS || !bit[ev->a]) {
		return;
	}
	uint8_t was = J->lkeys;

	J->lkeys = ev->v ? (uint8_t)(was | bit[ev->a]) : (uint8_t)(was & ~bit[ev->a]);
	if (ev->a == ENG_PLAY && ev->v && (was & 1u)) {
		J->lplay = e->blk;
	} else if (ev->a == ENG_PLAY && !ev->v && (was & 3u) == 3u &&
		   e->blk - J->lplay < TAP_BLOCKS && J->mode == ENG_JAM_PLAY) {
		jam_end(e);
	} else if ((ev->a == ENG_VUP || ev->a == ENG_VDN) && ev->v && J->mode == ENG_JAM_PLAY) {
		int mv = e->mvol;

		master_step(e, ev->a == ENG_VUP ? 1 : -1);
		J->hvol = (int8_t)(J->hvol + e->mvol - mv); /* (the hand's: kept over a loop point) */
	}
	/* the vol pair held 1 s, where it is the stop: a replay that loops stops by it too (jam_pre) */
	J->lpair = (J->lkeys & 12u) == 12u ? (was & 12u) == 12u ? J->lpair : e->blk : 0;
}

/* Live input in a looping replay (cfg.jam_loop), after jam_live's part (the stop, the master
 * volume): a key or fader is the hand's from its first event on, as in an overdub, for the rest
 * of the replay; the rocker's two sides go together (the song speed is theirs). A Play pressed
 * under the hand's Function is the stop's own and goes no further; the vol keys take nothing.
 */
static void jam_hand(struct eng *e, const struct eng_ev *ev)
{
	struct eng_jam *J = &e->jam;

	if (ev->type == ENG_EV_KEY && ev->a < ENG_KEYS) {
		unsigned bit = 1u << ev->a, take = bit & ROCKER ? ROCKER : bit;

		if (bit & VOLS) {
			return;
		}
		if (ev->a == ENG_PLAY && (ev->v ? J->lkeys & 1u : J->lkeys & 16u)) {
			J->lkeys = ev->v ? J->lkeys | 16u : J->lkeys & (uint8_t)~16u;
			return;
		}
		bool held = (e->keys & bit) || (ev->a == ENG_FN && e->snb.st == 1);

		if (!ev->v && !held) {
			return; /* an up on a key nobody holds */
		}
		if ((take & ~bit) & e->keys & ~J->taken) { /* the rocker's other side, held by the log: let go */
			on_key(e, ev->a == ENG_FWD ? ENG_RWD : ENG_FWD, false);
		}
		J->taken |= (uint16_t)take;
		if (ev->v) {
			if (held) {
				return; /* the log holds it: held by the hand now, nothing applied */
			}
		}
	} else if (ev->type == ENG_EV_FADER) {
		J->taken |= (uint16_t)(1u << (10 + (ev->a & 3)));
	} else {
		return;
	}
	J->snap = INT64_MIN;
	apply(e, ev);
}

/* Live input in an overdub's pass: a key or fader is the hand's from its first event on (a
 * down on a key the log holds: now held by the hand, nothing applied; an up on a key nobody
 * holds: nothing), applied and logged; the CPU guard applied and logged; read rates are the
 * log's.
 */
static void jam_od_in(struct eng *e, const struct eng_ev *ev)
{
	struct eng_jam *J = &e->jam;

	if (ev->type == ENG_EV_KEY && ev->a < ENG_KEYS) {
		bool held = (e->keys >> ev->a & 1u) || (ev->a == ENG_FN && e->snb.st == 1);

		if (!!ev->v == held) {
			J->taken |= (uint16_t)(held ? 1u << ev->a : 0u);
			return;
		}
		J->taken |= (uint16_t)(1u << ev->a);
	} else if (ev->type == ENG_EV_FADER) {
		J->taken |= (uint16_t)(1u << (10 + (ev->a & 3)));
	} else if (ev->type == ENG_EV_CPU) {
		J->late++; /* the source did not have it: a divergence from it, logged in the new */
	} else {
		return;
	}
	J->snap = INT64_MIN;
	apply(e, ev);
	jam_log(e, ev);
}

/* An input or I/O event at the block start: applied, and logged while recording. */
static void jam_in(struct eng *e, const struct eng_ev *ev)
{
	struct eng_jam *J = &e->jam;

	if (ev->type == ENG_EV_READ || ev->type == ENG_EV_USB) { /* the host's state: not logged */
		apply(e, ev);
		return;
	}
	if (J->od && J->mode == ENG_JAM_PLAY) {
		jam_od_in(e, ev);
		return;
	}
	if (J->mode >= ENG_JAM_LOAD) {
		if (ev->type != ENG_EV_RATE) { /* the log's read rate rules the replay */
			jam_live(e, ev);
			if (e->cfg.jam_loop && J->mode == ENG_JAM_PLAY) {
				jam_hand(e, ev);
			}
		}
		return;
	}
	J->snap = INT64_MIN;
	apply(e, ev);
	jam_log(e, ev);
}

/* An event just applied (J->snap: its snap point), into the recording's log. */
static void jam_log(struct eng *e, const struct eng_ev *ev)
{
	struct eng_jam *J = &e->jam;
	uint8_t b[6];

	if (!jam_rec(e)) {
		return;
	}
	switch (ev->type) {
	case ENG_EV_KEY:
		(void)jam_put(e, (uint8_t)(ENG_JE_KEY + (ev->a << 1 | (ev->v != 0))), b,
			      uleb(b, ev->v ? jam_snapz(e) : 0));
		break;
	case ENG_EV_FADER: {
		int n = ev->a & 3, v = ev->v > 1023 ? 1023 : ev->v, d = v - J->fv[n];

		/* (an overdub's J->fv decodes the log it plays: its own faders go absolute) */
		if (!J->od && J->fv[n] != 0xFFFFu && d >= -128 && d <= 127) {
			b[0] = (uint8_t)(int8_t)d;
			if (jam_put(e, (uint8_t)(ENG_JE_FDELTA + n), b, 1)) {
				J->fv[n] = (uint16_t)v;
			}
		} else {
			wr16(b, (uint16_t)v);
			if (jam_put(e, (uint8_t)(ENG_JE_FABS + n), b, 2) && !J->od) {
				J->fv[n] = (uint16_t)v;
			}
		}
		break;
	}
	case ENG_EV_RATE:
		wr16(b, ev->v);
		(void)jam_put(e, ENG_JE_RATE, b, 2);
		break;
	case ENG_EV_CPU:
		(void)jam_put(e, ENG_JE_CPU, NULL, 0);
		break;
	default:
		break;
	}
}

/* After this block's inputs: the checkpoint. */
static void jam_post(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	if (jam_rec(e) && J->at && J->at % ENG_JAM_CK == 0) {
		uint8_t b[2];

		wr16(b, jam_ck(e));
		(void)jam_put(e, ENG_JE_CK, b, 2);
	}
}

/* Block end: the jam's block count; the writer woken when there is work. */
static void jam_tail(struct eng *e)
{
	struct eng_jam *J = &e->jam;

	if (J->mode == ENG_JAM_REC || J->mode == ENG_JAM_PLAY) {
		J->at++;
	}
	unsigned w = J->od ? atomic_load_explicit(&J->oh, memory_order_relaxed) -
				     atomic_load_explicit(&J->ot, memory_order_relaxed)
			   : jam_avail(e);

	if ((jam_rec(e) && (w >= ENG_JAM_RING / 4 || eng_mrec_avail(e) >= ENG_MREC_RING / 2)) ||
	    ((J->mode == ENG_JAM_FILL || J->mode == ENG_JAM_PLAY) && (!J->eof || J->again) &&
	     jam_avail(e) < ENG_JAM_RING / 2 && e->blk % 4 == 0)) {
		jam_wake(e);
	}
}

static void jam_leds(const struct eng *e, uint16_t *L, int beat, float phase)
{
	const struct eng_jam *J = &e->jam;
	uint32_t t = e->blk;
	int ms = e->beat_q ? (int)(phase * (float)(e->beat_q >> 32) / 48.0f) : 1000;
	int flashes = J->mode == ENG_JAM_REC ? 2 : J->mode == ENG_JAM_PLAY ? 3 : 0;

	if (J->mode == ENG_JAM_ARMED) { /* the Play row blinks until the bar */
		for (int i = 4; i < 8; i++) {
			L[i] = t % ENG_MS(250) < ENG_MS(125) ? 1023 : 0;
		}
	}
	if (flashes && e->playing && beat == 0 && ms < 120 * flashes && ms % 120 < 60) {
		for (int i = 0; i < 8; i++) {
			L[i] = 1023; /* bar 1: recording double, playing triple */
		}
	}
	if (J->mode == ENG_JAM_REC && t - J->lplay < ENG_MS(300)) {
		for (int i = 0; i < 8; i++) {
			L[i] = 1023; /* the record start */
		}
	}
	if ((int32_t)(J->flash_saved - t) > 0) { /* saved: all 8 blink 3 times */
		for (int i = 0; i < 8; i++) {
			L[i] = (J->flash_saved - t - 1) / ENG_MS(150) % 2 ? 1023 : 0;
		}
	}
}

uint32_t eng_jam_get(struct eng *e, uint8_t *dst, uint32_t max)
{
	struct eng_jam *J = &e->jam;
	const uint8_t *r = J->od ? OD_RING(e) : J->ring;
	unsigned sz = J->od ? ENG_OD_RING : ENG_JAM_RING;
	atomic_uint *hp = J->od ? &J->oh : &J->head, *tp = J->od ? &J->ot : &J->tail;
	unsigned t = atomic_load_explicit(tp, memory_order_relaxed);
	unsigned h = atomic_load_explicit(hp, memory_order_acquire);
	uint32_t n = h - t < max ? h - t : max;

	for (uint32_t i = 0; i < n; i++) {
		dst[i] = r[(t + i) % sz];
	}
	atomic_store_explicit(tp, t + n, memory_order_release);
	return n;
}

uint32_t eng_jam_put(struct eng *e, const uint8_t *src, uint32_t n)
{
	struct eng_jam *J = &e->jam;
	unsigned h = atomic_load_explicit(&J->head, memory_order_relaxed);
	unsigned t = atomic_load_explicit(&J->tail, memory_order_acquire);
	uint32_t room = ENG_JAM_RING - (h - t);

	n = n < room ? n : room;
	for (uint32_t i = 0; i < n; i++) {
		J->ring[(h + i) % ENG_JAM_RING] = src[i];
	}
	atomic_store_explicit(&J->head, h + n, memory_order_release);
	return n;
}

void eng_jam_end_now(struct eng *e)
{
	if (e->jam.od && e->jam.mode == ENG_JAM_PLAY) {
		jam_end(e); /* an overdub's pass: saved as far as it went */
	} else if (e->jam.mode == ENG_JAM_REC) {
		jam_out(e, ENG_JE_END, NULL, 0);
		mrec_end(e);
		e->jam.mode = ENG_JAM_RECEND;
	} else if (e->jam.mode == ENG_JAM_ARMED) {
		e->jam.mode = ENG_JAM_IDLE;
		e->jam.ar = 0;
	}
}

bool eng_jam_take(struct eng *e, uint16_t item)
{
	if (item >= e->nitems || e->items[item].kind != ENG_IT_JAM ||
	    (e->jam.mode != ENG_JAM_IDLE && e->jam.mode != ENG_JAM_ARMED)) {
		return false;
	}
	if (e->cue_idx != item || e->scn.item != item) {
		e->cue_idx = item;
		e->cue = -1;
		e->hdr_want = -1;
		e->scn = (struct eng_scene){.item = (int16_t)item, .st = 1};
	}
	e->jam.want = true;
	return true;
}

void eng_jam_arm(struct eng *e)
{
	jam_toggle(e);
}

/* ---- setup ---- */

void eng_cfg_default(struct eng_cfg *c)
{
	*c = (struct eng_cfg){.pair_blocks = ENG_MS(50), .snap_on = true, .snap_grid = ENG_G16,
			      .late_ms = 30, .pickup_hint = true, .speed_q16 = 65536u,
			      .capacity = 900, .seed = 0x2545F491u, .glide_ms = 30, .mac_pickup = 20,
			      .budget_pct = 85, .rd_req_us = 130, .rd_blk_us = 120,
			      .live_hz = 64e6f, .brake = ENG_BRAKE_TAPE, .half = true, .bed = ENG_BED_LVL};
	memcpy(c->cost, eng_cycles, sizeof(c->cost));
}

void eng_init(struct eng *e, const struct eng_cfg *c, const struct eng_port *p)
{
	memset(e, 0, sizeof(*e));
	e->cfg = *c;
	e->port = *p;
	e->lv.vn = e->lv.slot = e->lv.to = e->lv.drop = -1;
	atomic_store(&e->lv.l.in.gain, 65536u);
	init_state(e);
}

/* Everything after the queues and the jam, from cfg (eng_init; a jam's fresh start). */
static void init_state(struct eng *e)
{
	const struct eng_cfg *c = &e->cfg;

	e->capacity = c->capacity;
	e->mvol = ENG_MVOL_DEF;
	e->master.v = e->master.tgt = (float)ENG_MVOL_DEF / MVOL_STEPS;
	e->bpb = 4;
	e->lead = e->cue = -1;
	e->hdr_want = -1;
	e->scn.item = -1;
	e->lchg = -1.0f;
	e->tape_v = 1.0f;
	e->tape_k[0] = 128; /* stop: 2 beats */
	e->tape_k[1] = 0;   /* start: half a beat */
	e->tape_k[2] = 102; /* curve exponent 1.8 */
	for (int id = 0; id < ENG_FX_N; id++) {
		e->fx[id].tgt = e->fx[id].by = -1;
	}
	e->brp.slot = e->brp.v = -1;
	e->dkey = -1;
	gr_reset(e);
	e->ctap = -1;
	e->ch.src = e->ch.csrc = e->ch.rk = e->ch.dfirst = e->ch.xs = -1;
	for (int i = 0; i < CH_WINS; i++) {
		e->nw[i].vn = -1;
	}
	e->ch.bend.v = e->ch.bend.tgt = 0.5f;
	e->ch.arng = c->seed ^ 0x6A09E667u;
	ch_init(&e->ch.dsp, c->seed ^ 0xBB67AE85u);
	fx_grain_init(&e->grain, c->seed ^ 0x27D4EB2Fu); /* its tables, once */
	for (int a = 0; a < ENG_ACTS; a++) { /* consumer ids 1-4 */
		e->rng[a] = c->seed ^ 0x9E3779B9u * (uint32_t)(a + 1);
	}
	for (int n = 0; n < ENG_SLOTS; n++) {
		struct eng_slot *s = &e->slot[n];

		s->rblend = s->blend = s->blendv = s->fg0 = s->fg1 = 1.0f;
		memset(s->ninst, -1, sizeof(s->ninst));
		fx_split_init(&s->sp);
		e->slot[n].mtl = -1;
		e->fpos[n] = 0xFFFFu;
		e->slot[n].mute.v = e->slot[n].mute.tgt = 1.0f;
		e->slot[n].va = e->slot[n].vb = e->slot[n].ptl = e->slot[n].rtl = -1;
	}
	for (int n = 0; n < ENG_VOICES; n++) {
		struct eng_voice *v = &e->voice[n];

		v->blk = n < 4 ? e->cache_a[n] : e->cache_b[n - 4];
		v->ncache = n < 4 ? ENG_CACHE : ENG_CACHE_B;
		v->npath = v->ncache - 4;
		v->tl = -1;
		v->dir = 1;
	}
	eng_lanes_set(e, NULL); /* the default lanes: unbound, drawable */
}

void eng_load(struct eng *e, const struct eng_song *s)
{
	int j = tl_add(e, s);

	e->tl[j].S = 0; /* the first song plays from its start */
	e->tl[j].run = true;
	e->cue = (int8_t)j;
	set_lead(e, j, false);
	for (int n = 0; n < ENG_SLOTS; n++) {
		e->slot[n].va = (int8_t)voice_alloc(e, n, j, n);
	}
}

void eng_set_list(struct eng *e, const struct eng_item *items, uint16_t n, uint16_t cur)
{
	e->items = items;
	e->nitems = n;
	e->cue_idx = cur;
}

/* struct eng_nk keeps a line of this file in 14 bits */
_Static_assert(__LINE__ < 16384, "struct eng_nk line");
