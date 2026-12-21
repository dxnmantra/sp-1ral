/*
 * sp-1ll hardware tuning record (tune.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "engine.h"
#include "tune.h"

#define SP1LL_TUNE_ROW(id, name, def, lo, hi, units) {name, units, def, lo, hi},
const struct sp1ll_tune_field sp1ll_tune_fields[SP1LL_TUNE_N] = {
	SP1LL_TUNE_FIELDS(SP1LL_TUNE_ROW)};
#undef SP1LL_TUNE_ROW

#define GAP      20 /* mV between neighboring levels */
#define PAIR_GAP 80 /* mV from the pair to any single key (~100 raw counts) */

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static void wr16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

void sp1ll_tune_default(struct sp1ll_tune *t)
{
	for (int i = 0; i < SP1LL_TUNE_N; i++) {
		t->v[i] = sp1ll_tune_fields[i].def;
	}
}

size_t sp1ll_tune_pack(const struct sp1ll_tune *t, uint8_t *buf)
{
	uint32_t crc;

	wr16(buf, SP1LL_TUNE_VERSION);
	wr16(buf + 2, SP1LL_TUNE_N);
	for (int i = 0; i < SP1LL_TUNE_N; i++) {
		wr16(buf + 4 + 2 * i, t->v[i]);
	}
	crc = eng_crc32(buf, 4 + 2 * SP1LL_TUNE_N);
	wr16(buf + 4 + 2 * SP1LL_TUNE_N, crc);
	wr16(buf + 6 + 2 * SP1LL_TUNE_N, crc >> 16);
	return SP1LL_TUNE_BYTES;
}

int sp1ll_tune_load(struct sp1ll_tune *t, const uint8_t *buf, size_t len)
{
	struct sp1ll_tune r = *t;
	size_t cnt;
	bool clamped = false;

	if (len == 0) {
		return SP1LL_TUNE_NONE;
	}
	if (len < 8 || rd16(buf) != SP1LL_TUNE_VERSION) {
		return SP1LL_TUNE_BAD;
	}
	cnt = rd16(buf + 2);
	if (len < 8 + 2 * cnt ||
	    eng_crc32(buf, 4 + 2 * cnt) !=
		    ((uint32_t)rd16(buf + 4 + 2 * cnt) | (uint32_t)rd16(buf + 6 + 2 * cnt) << 16)) {
		return SP1LL_TUNE_BAD;
	}
	if (cnt == 0) {
		return SP1LL_TUNE_NONE; /* no fields: the app's own record (its draws after it) */
	}
	for (size_t i = 0; i < cnt && i < SP1LL_TUNE_N; i++) {
		const struct sp1ll_tune_field *f = &sp1ll_tune_fields[i];
		uint16_t v = rd16(buf + 4 + 2 * i);

		r.v[i] = v < f->min ? f->min : v > f->max ? f->max : v;
		clamped |= r.v[i] != v;
	}
	if (!sp1ll_tune_sane(&r)) {
		return SP1LL_TUNE_BAD;
	}
	*t = r;
	return clamped ? SP1LL_TUNE_CLAMPED : SP1LL_TUNE_OK;
}

size_t sp1ll_tune_part(const uint8_t *buf, size_t len)
{
	size_t n = len >= 8 ? 8 + 2 * (size_t)rd16(buf + 2) : 0;

	if (!n || n > len || rd16(buf) != SP1LL_TUNE_VERSION ||
	    eng_crc32(buf, (uint32_t)n - 4) !=
		    ((uint32_t)rd16(buf + n - 4) | (uint32_t)rd16(buf + n - 2) << 16)) {
		return 0;
	}
	return n;
}

size_t sp1ll_tune_empty(uint8_t *buf)
{
	uint32_t crc;

	wr16(buf, SP1LL_TUNE_VERSION);
	wr16(buf + 2, 0);
	crc = eng_crc32(buf, 4);
	wr16(buf + 4, crc);
	wr16(buf + 6, crc >> 16);
	return 8;
}

bool sp1ll_tune_sane(const struct sp1ll_tune *t)
{
	const uint16_t *v = t->v;
	unsigned leds = 0;

	for (int i = SP1LL_T_TRACK_2; i <= SP1LL_T_TRACK_15; i++) {
		if (v[i] < v[i - 1] + GAP) {
			return false;
		}
	}
	if (v[SP1LL_T_PLAY_1] <= v[SP1LL_T_TRACK_15]) {
		return false;
	}
	for (int i = SP1LL_T_PLAY_2; i <= SP1LL_T_PLAY_4; i++) {
		if (v[i] <= v[i - 1]) {
			return false;
		}
	}
	for (int k = 0; k < 4; k++) { /* rwd, vol-, fwd, vol+: lo <= hi, gaps between keys */
		int lo = SP1LL_T_RWD_LO + 2 * k;

		if (v[lo] > v[lo + 1] || (k && v[lo] < v[lo - 1] + GAP)) {
			return false;
		}
	}
	if (v[SP1LL_T_PAIR] && v[SP1LL_T_PAIR] < PAIR_GAP) { /* all up is 0 mV */
		return false;
	}
	for (int i = SP1LL_T_RWD_LO; v[SP1LL_T_PAIR] && i <= SP1LL_T_VUP_HI; i++) {
		int d = (int)v[SP1LL_T_PAIR] - (int)v[i];

		if (d < PAIR_GAP && d > -PAIR_GAP) {
			return false;
		}
	}
	if (v[SP1LL_T_SAG_FWD] >= v[SP1LL_T_SAG_A] || v[SP1LL_T_SAG_RWD] >= v[SP1LL_T_SAG_A]) {
		return false; /* X = r / (A - r) */
	}
	for (int i = SP1LL_T_LED_1; i <= SP1LL_T_LED_8; i++) {
		leds |= 1u << v[i];
	}
	return leds == 0xFFu;
}

void sp1ll_tune_cfg(const struct sp1ll_tune *t, struct eng_cfg *c)
{
	static const struct {
		uint8_t f, cy;
	} map[] = {
		{SP1LL_T_CY_OVERHEAD, ENG_CY_OVERHEAD}, {SP1LL_T_CY_VOICE, ENG_CY_VOICE},
		{SP1LL_T_CY_RESAMPLE, ENG_CY_RESAMPLE}, {SP1LL_T_CY_XFADE, ENG_CY_XFADE},
		{SP1LL_T_CY_CUT, ENG_CY_CUT},           {SP1LL_T_CY_FILTER, ENG_CY_FILTER},
		{SP1LL_T_CY_SCOOP, ENG_CY_SCOOP},       {SP1LL_T_CY_MIDS, ENG_CY_MIDS},
		{SP1LL_T_CY_COLOR, ENG_CY_COLOR},       {SP1LL_T_CY_VERB, ENG_CY_VERB},
		{SP1LL_T_CY_WAH, ENG_CY_WAH},           {SP1LL_T_CY_DUCK, ENG_CY_DUCK},
		{SP1LL_T_CY_BREP, ENG_CY_BREP},         {SP1LL_T_CY_SEND, ENG_CY_SEND},
		{SP1LL_T_CY_BLEND, ENG_CY_BLEND},       {SP1LL_T_CY_LR2, ENG_CY_LR2},
		{SP1LL_T_CY_LR4, ENG_CY_LR4},           {SP1LL_T_CY_SHIFT, ENG_CY_SHIFT},
		{SP1LL_T_CY_SHIFT2, ENG_CY_SHIFT2},     {SP1LL_T_CY_GRAIN, ENG_CY_GRAIN},
		{SP1LL_T_CY_WARP, ENG_CY_WARP},         {SP1LL_T_CY_GSRC, ENG_CY_GSRC},
		{SP1LL_T_CY_PAD, ENG_CY_PAD},           {SP1LL_T_CY_PLUCK, ENG_CY_PLUCK},
		{SP1LL_T_CY_HARM, ENG_CY_HARM},         {SP1LL_T_CY_SARP, ENG_CY_SARP},
		{SP1LL_T_CY_BTAPE, ENG_CY_BTAPE},       {SP1LL_T_CY_BCRUSH, ENG_CY_BCRUSH},
		{SP1LL_T_CY_BWASH, ENG_CY_BWASH},
		{SP1LL_T_CY_UP, ENG_CY_UP},
		{SP1LL_T_CY_VDEC, ENG_CY_VDEC},
		{SP1LL_T_CY_MIDI, ENG_CY_MIDI},
	};

	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		c->cost[map[i].cy] = t->v[map[i].f];
	}
	c->budget_pct = (uint8_t)t->v[SP1LL_T_BUDGET_PCT];
	c->late_ms = (uint8_t)t->v[SP1LL_T_LATE_MS];
	c->glide_ms = t->v[SP1LL_T_GLIDE_MS];
	c->capacity = t->v[SP1LL_T_READ_SEED];
	c->rd_req_us = t->v[SP1LL_T_RD_REQ_US];
	c->rd_blk_us = t->v[SP1LL_T_RD_BLK_US];
	c->grain_mono = t->v[SP1LL_T_GRAIN_MONO] != 0;
	c->mac_pickup = t->v[SP1LL_T_MAC_PICKUP];
	c->brake = (uint8_t)t->v[SP1LL_T_BRAKE_STYLE]; /* the engine plays an unknown one as tape */
	c->half = t->v[SP1LL_T_LOFI_24K] != 0;
	c->bed = t->v[SP1LL_T_BED_LVL];
	c->pair = t->v[SP1LL_T_PAIR] != 0;
}

void sp1ll_ladder_track(struct sp1ll_ladder *l, const struct sp1ll_tune *t)
{
	memset(l, 0, sizeof(*l));
	for (int m = 1; m <= 15; m++) { /* mask bit i = Track i + 1 = ENG_T1 + i */
		l->mv[l->n] = t->v[SP1LL_T_TRACK_1 + m - 1];
		l->mask[l->n++] = (uint16_t)m;
	}
	for (int i = 0; i < 4; i++) {
		l->mv[l->n] = t->v[SP1LL_T_PLAY_1 + i];
		l->mask[l->n++] = 1u << ENG_PLAY;
	}
}

void sp1ll_ladder_vol(struct sp1ll_ladder *l, const struct sp1ll_tune *t)
{
	static const uint8_t key[4] = {ENG_RWD, ENG_VDN, ENG_FWD, ENG_VUP};

	memset(l, 0, sizeof(*l));
	for (int i = 0; i < 8; i++) {
		l->mv[l->n] = t->v[SP1LL_T_RWD_LO + i];
		l->mask[l->n++] = (uint16_t)(1u << key[i / 2]);
	}
	if (t->v[SP1LL_T_PAIR]) {
		l->mv[l->n] = t->v[SP1LL_T_PAIR];
		l->mask[l->n++] = (1u << ENG_VDN) | (1u << ENG_VUP);
	}
}

uint16_t sp1ll_ladder_decode(const struct sp1ll_ladder *l, int mv)
{
	int best = 0x7FFFFFFF, at = -1;

	for (int i = 0; i < l->n; i++) {
		int d = mv - (int)l->mv[i];

		d = d < 0 ? -d : d;
		if (d < best) {
			best = d;
			at = i;
		}
	}
	/* all up (0 mV) is compared last, as adc-keys does: a tie goes to the key */
	return at < 0 || (mv < 0 ? -mv : mv) < best ? 0 : l->mask[at];
}

uint16_t sp1ll_ladder_step(struct sp1ll_ladder *l, int mv)
{
	uint16_t cur = sp1ll_ladder_decode(l, mv);
	uint16_t chg = (uint16_t)((l->state ^ cur) & ~(l->last ^ cur));

	l->state ^= chg;
	l->last = cur;
	return chg;
}
