/* SPDX-License-Identifier: Apache-2.0 */
/* The baked wash: a song's wash is rendered before the upload, as up to WASH_LEVELS tracks
 * ("bakes") of the stems in its group, each the grains alone at one level's settings; the
 * player's fader 2 picks among them (wash_xf). A level is WASH_LAYERS grain engines (fx_grain,
 * the granular mode's) on the same input, their grains staggered: 8 to 32 grains at once. The
 * studio renders the bakes and plays them live with this code; the firmware only reads them.
 */
#ifndef SP1LL_WASH_H
#define SP1LL_WASH_H

#include "fx.h"

#define WASH_LEVELS 8
#define WASH_LAYERS 4
#define WASH_REC    16 /* a level's record */
#define WASH_MK_MS  25.0f /* the make-up: a change of its gain closes at this time constant (there in ~50 ms) */
#define WASH_MK_DB  12.0f /* ... and its most, dB (a gain byte: 0 none .. 255 this) */

/* A level's record, u8 each (WASH_REC bytes; the rest 0). */
enum { WASH_SIZE,    /* grain size, 10 ms .. 1 s */
       WASH_DENS,    /* grains at once in a layer: 1 + v * 7 / 255 */
       WASH_SPREAD,  /* position spray, timing jitter, pan */
       WASH_SCAN,    /* the read point's speed: 255 the song's, 0 still */
       WASH_FB,      /* feedback */
       WASH_KEEP,    /* sound on sound */
       WASH_REV,     /* the share of grains reversed */
       WASH_OCT,     /* the share on another note */
       WASH_DRIFT,   /* the read point wanders */
       WASH_TONE,    /* 128 open; low-pass below, high-pass above */
       WASH_PITCH,   /* 128 = the song's; -24 .. +24 semitones */
       WASH_TEX,     /* texture bits (fx_grain tex) */
       WASH_NLAYER,  /* layers, 1 .. WASH_LAYERS (0: 1) */
       WASH_HEAD,    /* the playhead: 255 the newest audio, 0 a window back */
       WASH_GAIN,    /* 0: unity, else v / 128 */
       WASH_MEM };   /* memory: how much of the song's earlier moments the grains get beside now (the
		      * renderer's: render.c mixes them into the level's input)
		      */

struct wash_lv {
	struct fx_grain g[WASH_LAYERS];
	float lag[WASH_LAYERS], dr, drt;
	bool back[WASH_LAYERS], on;
	uint32_t blk;
	float ein, eout; /* the level control: the source's power (fast up, 10 s down), the grains' (1 s) */
	float mk;        /* the make-up's gain as it is (on its way to the one asked for) */
};

/* idx: the level's place (its grains' seeds). */
void wash_lv_init(struct wash_lv *w, uint32_t idx);
/* One engine block (nb frames at the engine's rate, fx_hs): the group's sum in, the level's
 * grains out (wet only; ol / or are set, not added to).
 */
void wash_lv_run(struct wash_lv *w, const uint8_t *rec, const float *il, const float *ir, float *ol,
		 float *orr, int nb, float mk);
/* A level just begun, put where its scan and its drift's clock are after that many blocks with
 * these settings (a player that starts inside the song: its read point is where the bake's is
 * there; what the grains hold is the player's to fill by running the seconds before).
 */
void wash_lv_at(struct wash_lv *w, const uint8_t *rec, uint32_t blocks);

/* Fader 2 (f, 0..1) over n bakes: the bottom is the dry group, bake k sits at k / n, and
 * between two neighbors the lower one fades out as the upper comes in, at equal power (the
 * byte nearest a level: that level alone).
 * Returns the lower neighbor (0: the dry group, k: bake k; n: the last bake alone) and the two
 * gains.
 */
static inline int wash_xf(float f, int n, float *ga, float *gb)
{
	float x = (f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f) * (float)n;
	/* the fader is a byte, and a level seldom falls on one (4 levels: 63.75, 127.5, 191.25):
	 * the byte nearest a level is that level, with nothing of a neighbor in it; a level half
	 * way between two bytes (127.5) has both (0.51 of a byte: the half, whichever way it rounds)
	 */
	float near = (float)(int)(x + 0.5f), off = x > near ? x - near : near - x;

	x = off <= 0.51f * (float)n / 255.0f ? near : x;
	int lo = (int)x;

	if (lo >= n) {
		*ga = 1.0f;
		*gb = 0.0f;
		return n;
	}
	*ga = fx_sin1(0.25f * (1.0f - (x - (float)lo)));
	*gb = fx_sin1(0.25f * (x - (float)lo));
	return lo;
}

#endif
