/*
 * sp-1ll engine: the song header (CONTRACTS §12.2) as the engine needs it. Plain C, no
 * Zephyr: raw little-endian offsets, its own crc32, so host tools and tests share it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "engine.h"

uint32_t eng_crc32(const uint8_t *p, uint32_t n)
{
	uint32_t c = 0xFFFFFFFFu;

	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
		}
	}
	return ~c;
}

static uint32_t le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

const uint32_t eng_spd_q16[7] = {32768u, 43691u, 49152u, 65536u, 87381u, 98304u, 131072u};
const int8_t eng_spd_step[6] = {-3, -2, -1, 1, 2, 3};

uint32_t eng_spd_blocks(const struct eng_song *s, int i, int step)
{
	uint32_t sh = s->stem[i].sh, q = eng_spd_q16[step + 3];
	uint64_t stored = (s->frames + (1u << sh) - 1) >> sh;

	return s->stem[i].blocks ? (uint32_t)(((stored * 65536u + q - 1) / q + ENG_FPB - 1) / ENG_FPB) : 0;
}

/* The wash's rate (as engine.c's bk_sh): 24 kHz (1) when every stem is lo-fi. */
static uint32_t wash_sh(const struct eng_song *s)
{
	for (int i = 0; i < ENG_SLOTS; i++) {
		if (s->stem[i].blocks && !s->stem[i].sh) {
			return 0;
		}
	}
	return 1;
}

uint32_t eng_spd_wblocks(const struct eng_song *s, int step)
{
	uint32_t sh = wash_sh(s), q = eng_spd_q16[step + 3];
	uint64_t stored = ((uint64_t)s->frames + sh) >> sh;

	return (uint32_t)(((stored * 65536u + q - 1) / q + ENG_FPB - 1) / ENG_FPB);
}

uint32_t eng_spd_lba(const struct eng_song *s)
{
	uint32_t end = s->notes ? s->notes + s->notes_len : 1;

	if (s->nbake) { /* after the wash's tracks */
		return s->bake + s->nbake * (uint32_t)__builtin_popcount(s->bgrp) * s->blen;
	}
	for (int i = 0; i < ENG_SLOTS; i++) {
		uint32_t to = s->stem[i].blocks ? s->stem[i].lba - s->lba + s->stem[i].blocks : 0;

		end = to > end ? to : end;
	}
	return s->lba + end;
}

uint32_t eng_spd_track(const struct eng_song *s, int i, int lv, int step, uint32_t *blocks)
{
	uint32_t at = eng_spd_lba(s), nt = s->nbake * (uint32_t)__builtin_popcount(s->bgrp);

	*blocks = 0;
	for (int k = 0; k < 6; k++) {
		int st = eng_spd_step[k];
		uint32_t wb = eng_spd_wblocks(s, st);

		if (!(s->spd >> k & 1u)) {
			continue;
		}
		for (int n = 0; n < ENG_SLOTS; n++) {
			uint32_t nb = eng_spd_blocks(s, n, st);

			if (st == step && !lv && n == i) {
				*blocks = nb;
				return at;
			}
			at += nb;
		}
		if (st == step && lv) {
			*blocks = wb;
			return at + (uint32_t)(i * s->nbake + lv - 1) * wb;
		}
		at += nt * wb;
	}
	return 0;
}

/* 10^(q / 80) (q in 0.25 dB steps) by repeated multiplication: deterministic, no libm. */
static float trim_gain(int q)
{
	const float up = 1.0292005f; /* 10^(1/80) */
	float g = 1.0f;

	for (int i = 0; i < (q < 0 ? -q : q); i++) {
		g = q < 0 ? g / up : g * up;
	}
	return g;
}

bool eng_chain_parse(const uint8_t *r, struct eng_chain *c)
{
	memset(c, 0, sizeof(*c));
	if (!(r[0] & 1u)) {
		static const uint8_t def[4] = {1, 2, 0, 4}; /* filter > color > (empty) > space */

		memcpy(c->type, def, 4);
		memset(c->grid, 1, 4);
		c->blend = 255;
		return false;
	}
	unsigned gone = 0;

	c->xo = r[0] >> 1 & 3u;
	c->xo = c->xo > 2 ? 0 : c->xo;
	c->split = r[0] >> 3 & 7u;
	c->split = c->split > 4 ? 4 : c->split;
	c->xf = r[1];
	for (int i = 0; i < 4; i++) {
		c->type[i] = r[2 + i / 2] >> (4 * (i & 1)) & 15u;
		gone |= c->type[i] == 3 ? 1u << i : 0u; /* 3 was granular: an empty node, off */
		c->type[i] = c->type[i] > 6 || c->type[i] == 3 ? 0 : c->type[i];
		c->grid[i] = r[6 + i / 2] >> (4 * (i & 1)) & 15u;
		c->grid[i] = c->grid[i] > 5 ? 1 : c->grid[i];
		memcpy(c->param[i], r + 8 + ENG_KNOBS * i, ENG_KNOBS);
	}
	c->on = r[4] & 15u & ~gone;
	c->blend = r[5];
	c->capture = r[44];
	c->gtex = r[45];
	c->tag = (uint16_t)(r[46] | r[47] << 8);
	return true;
}

void eng_chain_pack(const struct eng_chain *c, uint8_t *r)
{
	memset(r, 0, 48);
	r[0] = (uint8_t)(1u | (c->xo & 3u) << 1 | (c->split & 7u) << 3);
	r[1] = c->xf;
	for (int i = 0; i < 4; i++) {
		r[2 + i / 2] |= (uint8_t)((c->type[i] & 15u) << (4 * (i & 1)));
		r[6 + i / 2] |= (uint8_t)((c->grid[i] & 15u) << (4 * (i & 1)));
		memcpy(r + 8 + ENG_KNOBS * i, c->param[i], ENG_KNOBS);
	}
	r[4] = c->on & 15u;
	r[5] = c->blend;
	r[44] = c->capture;
	r[45] = c->gtex;
	r[46] = (uint8_t)c->tag;
	r[47] = (uint8_t)(c->tag >> 8);
}

int eng_song_parse(const uint8_t *h, uint32_t lba, uint32_t blocks, struct eng_song *s)
{
	memset(s, 0, sizeof(*s));
	unsigned ver = h[8] | h[9] << 8;

	/* version 2: stems at their own rates (byte 198); version 1 firmware refuses it */
	if (memcmp(h, "SP1LSNG1", 8) != 0 || (ver != 1 && ver != 2) || (h[10] | h[11] << 8) != 0 ||
	    (le32(h + 12) != ENG_RATE && le32(h + 12) != ENG_RATE / 2 && le32(h + 12) != ENG_RATE / 4) ||
	    le32(h + 508) != eng_crc32(h, 508)) {
		return -1;
	}
	s->uid = le32(h + 508); /* the uid: the header's crc32 */
	s->lba = lba;
	s->frames = le32(h + 16); /* 48 kHz frames at every rate: a lo-fi block holds 505 x 2^sh */
	s->sh = (uint8_t)(le32(h + 12) == ENG_RATE ? 0 : le32(h + 12) == ENG_RATE / 2 ? 1 : 2);
	s->hiss = h[504];
	s->bpm = le32(h + 20);
	s->downbeat = le32(h + 24);
	s->beats_per_bar = h[28] ? h[28] : 4;
	s->tflags = h[31];
	s->cue = le32(h + 32);
	memcpy(s->hcue, h + 36, sizeof(s->hcue));
	s->roll = h[196] ? h[196] : 0xE4u; /* 0 = drums, bass, other, vocals */
	s->mono = h[197] & 15u;            /* stems stored mono (0.17.0; 0 before) */
	s->key = (uint8_t)((h[29] & 0x80u) | ((h[29] & 15u) < 12 ? h[29] & 15u : 0u));
	s->nokey = h[30] == 0;
	memcpy(s->chord, h + 120, sizeof(s->chord));
	uint32_t nst = le32(h + 492), nlen = (uint32_t)(h[496] | h[497] << 8);

	if (nst >= 1 && nlen >= 2 && nst < blocks && nlen <= blocks - nst) { /* else no note track */
		s->notes = nst;
		s->notes_len = (uint16_t)nlen;
		s->notes_bits = h[498] & 0x1Fu;
	}
	uint32_t end = 1, bsh = 1; /* the end of the stems; the bakes' rate: 24 kHz when every stem is lo-fi */

	for (int i = 0; i < ENG_SLOTS; i++) {
		const uint8_t *st = h + 48 + 16 * i;
		uint32_t start = le32(st), len = le32(st + 4);
		uint8_t sh = ver == 2 ? (uint8_t)(h[198] >> 2 * i & 3u) : s->sh;
		uint32_t stored = (s->frames + (1u << sh) - 1) >> sh, need = (stored + ENG_FPB - 1) / ENG_FPB;

		if (sh > 2) {
			return -1;
		}
		s->stem[i].sh = sh;
		int p = (int)((h[505] | h[506] << 8 | h[507] << 16) >> 6 * i & 63u);

		s->stem[i].pan = (int8_t)(p >= 32 ? (p == 32 ? -31 : p - 64) : p);
		s->stem[i].role = st[8];
		memcpy(s->stem[i].chain, h + 200 + 48 * i, 48);
		memcpy(s->stem[i].macro, h + 392 + 25 * i, 25);
		if (len == 0) {
			continue; /* no stem: the slot stays silent */
		}
		if (start < 1 || start >= blocks || len > blocks - start || len < need) {
			return -1;
		}
		bsh = sh ? bsh : 0;
		s->stem[i].lba = lba + start;
		s->stem[i].blocks = len;
		s->stem[i].gain = trim_gain((int8_t)st[9]);
		end = start + len > end ? start + len : end;
	}
	/* the baked wash (byte 499: the levels, the washed stems): a track a washed stem and level,
	 * all of one length, the last one ending at the extent's last block (their table, not read
	 * here). A song baked as one track a level for its whole group does not pass (its tracks
	 * are too few for its stems): it plays dry.
	 */
	uint32_t nb = h[499] & 15u, nt = nb * (uint32_t)__builtin_popcount(h[499] >> 4), room, sp = 0;

	end = s->notes && s->notes + s->notes_len > end ? s->notes + s->notes_len : end;
	/* the baked speeds (byte 199) lie after the wash's tracks: at each step named every stem,
	 * then every wash track; then one empty block where their blocks and the table's blocks
	 * past its first divide by the wash's track count (2 or more: a player from before byte 199
	 * then finds a length that does not divide, no wash). The table is 1 block for 28 tracks
	 * and one more for every 31 more. They and the wash are found whole or not at all: no room
	 * for them, a wash that does not check out beside them, blocks left over: the song has neither
	 */
	uint32_t tracks = nt, tb = 1;
	bool wash = nt && nb <= 8 && nt <= 28;

	for (int k = 0; k < 6; k++) {
		for (int i = 0; h[199] >> k & 1u && i < ENG_SLOTS; i++) {
			sp += eng_spd_blocks(s, i, eng_spd_step[k]);
			tracks += s->stem[i].blocks != 0;
		}
		if (h[199] >> k & 1u && wash) {
			sp += nt * eng_spd_wblocks(s, eng_spd_step[k]);
			tracks += nt;
		}
	}
	tb += sp && tracks > 28 ? (tracks - 28 + 30) / 31 : 0;
	sp += sp && nt > 1 && (sp + tb - 1) % nt == 0;
	room = blocks > tb + end ? blocks - tb - end : 0;
	if (room < sp || (sp && !wash && (nt || room != sp))) {
		return 0;
	}
	room -= sp;
	if (wash && room && room % nt == 0 &&
	    room / nt >= (((s->frames + bsh) >> bsh) + ENG_FPB - 1) / ENG_FPB) {
		s->nbake = nb;
		s->bgrp = h[499] >> 4;
		s->blen = room / nt;
		s->bake = lba + end;
	}
	s->spd = sp && (!nt || s->nbake) ? h[199] & 0xBFu : 0;
	return 0;
}
