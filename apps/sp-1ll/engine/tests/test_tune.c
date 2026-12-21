/*
 * Host test for the sp-1ll tuning record (tune.c): pack / load round trip, the clamp and
 * reject cases, the ladder sanity guards, ladder decoding (every key and combination of any
 * accepted table decodes to itself) and the two-sample debounce.
 *   test_tune            the checks
 *   test_tune --dump     the field table and the default record as JSON (tools/sprl_tune.py
 *                        compares its mirror with it)
 *   test_tune --load HEX load a record: prints the status and the record as loaded, packed
 * Run: apps/sp-1ll/engine/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"
#include "tune.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

static uint8_t buf[SP1LL_TUNE_BYTES + 64];

static void hex(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		printf("%02x", p[i]);
	}
}

/* Pack t, then load it over the defaults: the status. */
static int roundtrip(const struct sp1ll_tune *t, struct sp1ll_tune *out)
{
	size_t n = sp1ll_tune_pack(t, buf);

	sp1ll_tune_default(out);
	return sp1ll_tune_load(out, buf, n);
}

static void reseal(size_t len)
{
	uint32_t c = eng_crc32(buf, len - 4);

	for (int i = 0; i < 4; i++) {
		buf[len - 4 + i] = (uint8_t)(c >> 8 * i);
	}
}

static void test_record(void)
{
	struct sp1ll_tune d, t, o;
	size_t n;

	sp1ll_tune_default(&d);
	CHECK(sp1ll_tune_sane(&d));
	for (int i = 0; i < SP1LL_TUNE_N; i++) {
		const struct sp1ll_tune_field *f = &sp1ll_tune_fields[i];

		CHECK(f->min <= f->def && f->def <= f->max);
	}
	CHECK(roundtrip(&d, &o) == SP1LL_TUNE_OK && !memcmp(&o, &d, sizeof(d)));
	/* a custom record: every field moved inside its range, the ladders kept sane */
	t = d;
	t.v[SP1LL_T_PAIR] = 2600;
	t.v[SP1LL_T_SCAN_MS] = 10;
	t.v[SP1LL_T_CY_VERB] = 222;
	for (int i = 0; i < 8; i++) {
		t.v[SP1LL_T_LED_1 + i] = (uint16_t)(7 - i);
	}
	CHECK(roundtrip(&t, &o) == SP1LL_TUNE_OK && !memcmp(&o, &t, sizeof(t)));
	/* no record */
	o = d;
	CHECK(sp1ll_tune_load(&o, buf, 0) == SP1LL_TUNE_NONE && !memcmp(&o, &d, sizeof(d)));
	/* clamp: out of range fields come back at their bound */
	t = d;
	t.v[SP1LL_T_BUDGET_PCT] = 99;
	t.v[SP1LL_T_SCAN_MS] = 1;
	CHECK(roundtrip(&t, &o) == SP1LL_TUNE_CLAMPED && o.v[SP1LL_T_BUDGET_PCT] == 95 &&
	      o.v[SP1LL_T_SCAN_MS] == 4);
	/* reject: crc, version, count, length; the defaults stay */
	n = sp1ll_tune_pack(&t, buf);
	buf[10] ^= 1;
	o = d;
	CHECK(sp1ll_tune_load(&o, buf, n) == SP1LL_TUNE_BAD && !memcmp(&o, &d, sizeof(d)));
	n = sp1ll_tune_pack(&d, buf);
	buf[0] = 2;
	reseal(n);
	CHECK(sp1ll_tune_load(&o, buf, n) == SP1LL_TUNE_BAD);
	n = sp1ll_tune_pack(&d, buf);
	CHECK(sp1ll_tune_load(&o, buf, n - 1) == SP1LL_TUNE_BAD);
	CHECK(sp1ll_tune_load(&o, buf, 7) == SP1LL_TUNE_BAD);
	CHECK(sp1ll_tune_load(&o, buf, n + 48) == SP1LL_TUNE_OK && sp1ll_tune_part(buf, n + 48) == n);
	CHECK(sp1ll_tune_part(buf, n - 1) == 0);
	buf[2] = buf[3] = 0; /* 0 fields: the app's own record, the defaults */
	reseal(8);
	CHECK(sp1ll_tune_load(&o, buf, 8) == SP1LL_TUNE_NONE && sp1ll_tune_part(buf, 56) == 8);
	CHECK(sp1ll_tune_empty(buf + 100) == 8 && !memcmp(buf, buf + 100, 8));
	/* a shorter record (an older layout): the rest stays default */
	t = d;
	t.v[SP1LL_T_TRACK_1] = 190;
	n = sp1ll_tune_pack(&t, buf);
	buf[2] = 3;
	buf[3] = 0;
	reseal(14);
	sp1ll_tune_default(&o);
	CHECK(sp1ll_tune_load(&o, buf, 14) == SP1LL_TUNE_OK && o.v[SP1LL_T_TRACK_1] == 190 &&
	      !memcmp(&o.v[1], &d.v[1], sizeof(d.v) - 2));
	/* a longer one (a newer layout): the extra fields are ignored */
	n = sp1ll_tune_pack(&t, buf);
	buf[2] = SP1LL_TUNE_N + 2;
	memset(buf + n - 4, 0x5A, 4);
	reseal(n + 4);
	sp1ll_tune_default(&o);
	CHECK(sp1ll_tune_load(&o, buf, n + 4) == SP1LL_TUNE_OK && !memcmp(&o, &t, sizeof(t)));
	/* the record's defaults are the engine's */
	struct eng_cfg c0, c1;

	eng_cfg_default(&c0);
	c1 = c0;
	sp1ll_tune_cfg(&d, &c1);
	CHECK(!memcmp(&c0, &c1, sizeof(c0)));
	CHECK(!c1.pair); /* the pair's level not set: Function + Play is the stop */
	d.v[SP1LL_T_PAIR] = 2200;
	sp1ll_tune_cfg(&d, &c1);
	CHECK(c1.pair); /* set: the pair held is */
	d.v[SP1LL_T_PAIR] = 0;
	/* the tape bed's level: 0 (off) to twice the default (+ 6 dB), over that clamped; a record
	 * from before the field (90 fields) plays the default
	 */
	CHECK(SP1LL_T_BED_LVL == 90 && sp1ll_tune_fields[SP1LL_T_BED_LVL].def == ENG_BED_LVL &&
	      sp1ll_tune_fields[SP1LL_T_BED_LVL].min == 0 &&
	      sp1ll_tune_fields[SP1LL_T_BED_LVL].max == 2 * ENG_BED_LVL && c0.bed == ENG_BED_LVL);
	t = d;
	t.v[SP1LL_T_BED_LVL] = 0;
	CHECK(roundtrip(&t, &o) == SP1LL_TUNE_OK && o.v[SP1LL_T_BED_LVL] == 0);
	sp1ll_tune_cfg(&o, &c1);
	CHECK(c1.bed == 0);
	t.v[SP1LL_T_BED_LVL] = 60000;
	CHECK(roundtrip(&t, &o) == SP1LL_TUNE_CLAMPED && o.v[SP1LL_T_BED_LVL] == 2 * ENG_BED_LVL);
	t.v[SP1LL_T_BED_LVL] = 100;
	n = sp1ll_tune_pack(&t, buf);
	buf[2] = 90;
	reseal(4 + 2 * 90 + 4);
	sp1ll_tune_default(&o);
	CHECK(sp1ll_tune_load(&o, buf, 4 + 2 * 90 + 4) == SP1LL_TUNE_OK && o.v[SP1LL_T_BED_LVL] == ENG_BED_LVL);
	printf("  record: %d fields, %d bytes\n", SP1LL_TUNE_N, SP1LL_TUNE_BYTES);
}

/* Every insane table is rejected whole. */
static void test_guards(void)
{
	struct sp1ll_tune d, t, o;

	sp1ll_tune_default(&d);
	t = d; /* two Track levels swapped */
	t.v[SP1LL_T_TRACK_8] = d.v[SP1LL_T_TRACK_9];
	t.v[SP1LL_T_TRACK_9] = d.v[SP1LL_T_TRACK_8];
	CHECK(!sp1ll_tune_sane(&t) && roundtrip(&t, &o) == SP1LL_TUNE_BAD);
	t = d; /* T1+T4 too close to T4 */
	t.v[SP1LL_T_TRACK_9] = (uint16_t)(d.v[SP1LL_T_TRACK_8] + 19);
	CHECK(!sp1ll_tune_sane(&t));
	t.v[SP1LL_T_TRACK_9] = (uint16_t)(d.v[SP1LL_T_TRACK_8] + 20);
	CHECK(sp1ll_tune_sane(&t));
	t = d; /* Play on or under all four Tracks */
	t.v[SP1LL_T_PLAY_1] = d.v[SP1LL_T_TRACK_15];
	CHECK(!sp1ll_tune_sane(&t));
	t = d;
	t.v[SP1LL_T_PLAY_3] = t.v[SP1LL_T_PLAY_2];
	CHECK(!sp1ll_tune_sane(&t));
	t = d; /* a key's levels reversed, two keys overlapping, too close */
	t.v[SP1LL_T_FWD_LO] = (uint16_t)(d.v[SP1LL_T_FWD_HI] + 1);
	CHECK(!sp1ll_tune_sane(&t));
	t = d;
	t.v[SP1LL_T_VDN_LO] = d.v[SP1LL_T_RWD_HI];
	CHECK(!sp1ll_tune_sane(&t));
	t.v[SP1LL_T_VDN_LO] = (uint16_t)(d.v[SP1LL_T_RWD_HI] + 19);
	CHECK(!sp1ll_tune_sane(&t));
	t.v[SP1LL_T_VDN_LO] = (uint16_t)(d.v[SP1LL_T_RWD_HI] + 20);
	CHECK(sp1ll_tune_sane(&t));
	/* the pair: 80 mV from every single level */
	for (int i = SP1LL_T_RWD_LO; i <= SP1LL_T_VUP_HI; i++) {
		t = d;
		t.v[SP1LL_T_PAIR] = (uint16_t)(d.v[i] + 79);
		CHECK(!sp1ll_tune_sane(&t));
		t.v[SP1LL_T_PAIR] = (uint16_t)(d.v[i] - 79);
		CHECK(!sp1ll_tune_sane(&t));
	}
	t = d;
	t.v[SP1LL_T_PAIR] = 2600;
	CHECK(sp1ll_tune_sane(&t));
	t = d; /* the sag model: r < A */
	t.v[SP1LL_T_SAG_FWD] = t.v[SP1LL_T_SAG_A];
	CHECK(!sp1ll_tune_sane(&t));
	t = d; /* the LED map: a permutation */
	t.v[SP1LL_T_LED_3] = 0;
	CHECK(!sp1ll_tune_sane(&t) && roundtrip(&t, &o) == SP1LL_TUNE_BAD);
	/* clamping alone never makes a table sane by accident: a clamped insane one is rejected */
	t = d;
	t.v[SP1LL_T_TRACK_1] = 3000; /* clamps to 330 ... */
	t.v[SP1LL_T_TRACK_2] = 0;    /* ... and 214: Track 2 under Track 1 */
	CHECK(roundtrip(&t, &o) == SP1LL_TUNE_BAD);
}

static uint32_t rng = 2463534242u;
static uint32_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

/* Each level decodes to its keys at the level and halfway (less 1 mV) to its neighbors. */
static bool decodes(const struct sp1ll_ladder *l)
{
	for (int i = 0; i < l->n; i++) {
		int at = l->mv[i], lo = 0, hi = 4000;

		for (int k = 0; k < l->n; k++) {
			if (l->mv[k] < at && l->mv[k] >= lo) {
				lo = l->mv[k];
			}
			if (l->mv[k] > at && l->mv[k] <= hi) {
				hi = l->mv[k];
			}
		}
		uint16_t m = l->mask[i];

		if (sp1ll_ladder_decode(l, at) != m ||
		    (at - lo > 2 && sp1ll_ladder_decode(l, at - (at - lo) / 2 + 1) != m) ||
		    (hi - at > 2 && sp1ll_ladder_decode(l, at + (hi - at) / 2 - 1) != m)) {
			return false;
		}
	}
	return sp1ll_ladder_decode(l, 0) == 0 && sp1ll_ladder_decode(l, 20) == 0;
}

static void test_decode(void)
{
	struct sp1ll_tune d, t;
	struct sp1ll_ladder tr, vo;
	int accepted = 0;

	sp1ll_tune_default(&d);
	sp1ll_ladder_track(&tr, &d);
	sp1ll_ladder_vol(&vo, &d);
	CHECK(decodes(&tr) && decodes(&vo) && vo.n == 8);
	CHECK(sp1ll_ladder_decode(&tr, 1156) == ((1u << ENG_T1) | (1u << ENG_T4)));
	CHECK(sp1ll_ladder_decode(&tr, 1600) == 1u << ENG_PLAY);
	/* U1's readings (HARDWARE-LOG 2026-12-18): all four Tracks 1548, T2+T3+T4 1495, Play + Track 4 1911 */
	CHECK(sp1ll_ladder_decode(&tr, 1548) == 0xFu && sp1ll_ladder_decode(&tr, 1495) == 0xEu);
	CHECK(sp1ll_ladder_decode(&tr, 1911) == 1u << ENG_PLAY);
	/* the defaults decode as adc-keys does: Play needs >= 1574 mV, all four Tracks below */
	CHECK(sp1ll_ladder_decode(&tr, 1573) == 0xFu && sp1ll_ladder_decode(&tr, 1574) == 1u << ENG_PLAY);
	CHECK(sp1ll_ladder_decode(&vo, 2600) == 1u << ENG_VUP); /* no pair level: never both */
	t = d;
	t.v[SP1LL_T_PAIR] = 2600;
	sp1ll_ladder_vol(&vo, &t);
	CHECK(sp1ll_ladder_decode(&vo, 2590) == ((1u << ENG_VDN) | (1u << ENG_VUP)));
	/* random tables: every one the guards accept keeps every key and combination reachable */
	for (int r = 0; r < 20000; r++) {
		t = d;
		for (int i = SP1LL_T_TRACK_1; i <= SP1LL_T_PAIR; i++) {
			const struct sp1ll_tune_field *f = &sp1ll_tune_fields[i];
			int span = r < 10000 ? 25 : f->max - f->min;
			int v = (int)d.v[i] + (int)(rnd() % (uint32_t)(2 * span + 1)) - span;

			if (i > SP1LL_T_PLAY_1 && i <= SP1LL_T_PLAY_4 && r < 15000) {
				v = t.v[i - 1] + d.v[i] - d.v[i - 1]; /* Play's levels move together */
			}
			t.v[i] = (uint16_t)(v < f->min ? f->min : v > f->max ? f->max : v);
		}
		if (!sp1ll_tune_sane(&t)) {
			continue;
		}
		accepted++;
		sp1ll_ladder_track(&tr, &t);
		sp1ll_ladder_vol(&vo, &t);
		CHECK(decodes(&tr) && decodes(&vo));
	}
	CHECK(accepted > 100);
	printf("  ladders: %d random tables accepted, every level decodes to its keys\n", accepted);
}

static void test_debounce(void)
{
	struct sp1ll_tune d;
	struct sp1ll_ladder l;

	sp1ll_tune_default(&d);
	sp1ll_ladder_track(&l, &d);
	CHECK(sp1ll_ladder_step(&l, 190) == 0 && l.state == 0); /* one sample: not yet */
	CHECK(sp1ll_ladder_step(&l, 190) == 1u && l.state == 1u);
	CHECK(sp1ll_ladder_step(&l, 1156) == 0 && l.state == 1u); /* a glitch through T1+T4 */
	CHECK(sp1ll_ladder_step(&l, 190) == 0 && l.state == 1u);
	CHECK(sp1ll_ladder_step(&l, 0) == 0 && sp1ll_ladder_step(&l, 0) == 1u && l.state == 0);
}

int main(int argc, char **argv)
{
	struct sp1ll_tune t;

	if (argc == 2 && !strcmp(argv[1], "--dump")) {
		sp1ll_tune_default(&t);
		printf("{\"version\": %d, \"fields\": [", SP1LL_TUNE_VERSION);
		for (int i = 0; i < SP1LL_TUNE_N; i++) {
			const struct sp1ll_tune_field *f = &sp1ll_tune_fields[i];

			printf("%s[\"%s\", %u, %u, %u]", i ? ", " : "", f->name, f->def, f->min, f->max);
		}
		printf("], \"default\": \"");
		hex(buf, sp1ll_tune_pack(&t, buf));
		printf("\"}\n");
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "--load")) {
		size_t n = strlen(argv[2]) / 2;
		uint8_t *p = malloc(n + 1);

		for (size_t i = 0; i < n; i++) {
			unsigned b;

			sscanf(argv[2] + 2 * i, "%2x", &b);
			p[i] = (uint8_t)b;
		}
		sp1ll_tune_default(&t);
		printf("%d ", sp1ll_tune_load(&t, p, n));
		hex(buf, sp1ll_tune_pack(&t, buf));
		printf("\n");
		free(p);
		return 0;
	}
	test_record();
	test_guards();
	test_decode();
	test_debounce();
	printf("test_tune: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
