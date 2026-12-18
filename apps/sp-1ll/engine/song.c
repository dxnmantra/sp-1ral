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

int eng_song_parse(const uint8_t *h, uint32_t lba, uint32_t blocks, struct eng_song *s)
{
	memset(s, 0, sizeof(*s));
	if (memcmp(h, "SP1LSNG1", 8) != 0 || (h[8] | h[9] << 8) != 1 || (h[10] | h[11] << 8) != 0 ||
	    le32(h + 12) != ENG_RATE || le32(h + 508) != eng_crc32(h, 508)) {
		return -1;
	}
	s->lba = lba;
	s->frames = le32(h + 16);
	s->bpm = le32(h + 20);
	s->downbeat = le32(h + 24);
	s->beats_per_bar = h[28] ? h[28] : 4;
	s->tflags = h[31];
	s->cue = le32(h + 32);
	s->roll = h[196] ? h[196] : 0xE4u; /* 0 = drums, bass, other, vocals */
	uint32_t need = (s->frames + ENG_FPB - 1) / ENG_FPB;

	for (int i = 0; i < ENG_SLOTS; i++) {
		const uint8_t *st = h + 48 + 16 * i;
		uint32_t start = le32(st), len = le32(st + 4);

		s->stem[i].role = st[8];
		memcpy(s->stem[i].chain, h + 200 + 48 * i, 48);
		memcpy(s->stem[i].macro, h + 392 + 25 * i, 25);
		if (len == 0) {
			continue; /* no stem: the slot stays silent */
		}
		if (start < 1 || start >= blocks || len > blocks - start || len < need) {
			return -1;
		}
		s->stem[i].lba = lba + start;
		s->stem[i].blocks = len;
		s->stem[i].gain = trim_gain((int8_t)st[9]);
	}
	return 0;
}
