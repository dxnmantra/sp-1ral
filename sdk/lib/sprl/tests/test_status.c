/*
 * Host test for the status patterns (status_pat.c, CONTRACTS §13). Run: tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <sprl/status.h>

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

static uint8_t L[8];

/* the frame as a string: '.' off, 'l' low, 'F' full, '?' anything else */
static const char *show(int state, uint32_t arg, uint32_t t, bool *more)
{
	static char s[9];

	*more = sprl_status_frame(state, arg, t, L);
	for (int i = 0; i < 8; i++) {
		s[i] = L[i] == 0 ? '.' : L[i] == SPRL_ST_LOW ? 'l' : L[i] == SPRL_ST_FULL ? 'F' : '?';
	}
	return s;
}

static bool is(int state, uint32_t arg, uint32_t t, const char *want, bool want_more)
{
	bool more;
	const char *got = show(state, arg, t, &more);

	if (strcmp(got, want) != 0 || more != want_more) {
		printf("  state %d arg %u t %u: got %s/%d want %s/%d\n", state, arg, t, got, more,
		       want, want_more);
		return false;
	}
	return true;
}

int main(void)
{
	/* off: nothing, over */
	CHECK(is(SPRL_ST_OFF, 0, 0, "........", false));
	CHECK(is(99, 0, 0, "........", false));

	/* the breath: dark at 0, eased up, held at low 700-1700 ms, eased down, dark from 2400 */
	CHECK(is(SPRL_ST_PROGRESS, 0, 0, "........", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, 350, "?.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, 700, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, 1699, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, 2050, "?.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, 2400, "........", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, SPRL_ST_BREATH_MS + 1000, "l.......", true));
	for (uint32_t t = 0, prev = 0; t < SPRL_ST_UP_MS + SPRL_ST_HOLD_MS; t += 5) { /* rises */
		(void)sprl_status_frame(SPRL_ST_PROGRESS, 0, t, L);
		CHECK(L[0] >= prev && L[0] <= SPRL_ST_LOW);
		prev = L[0];
	}

	/* loading: the breath across the Track row, each LED 350 ms behind its left neighbor */
	CHECK(is(SPRL_ST_LOADING, 0, 0, "ll?.....", true));
	CHECK(is(SPRL_ST_LOADING, 0, 700, "?lll....", true));
	CHECK(is(SPRL_ST_LOADING, 0, 1750, "..??....", true));
	for (uint32_t t = 0; t < 3000; t += 5) {
		uint8_t a2[8];

		(void)sprl_status_frame(SPRL_ST_LOADING, 0, t, L);
		(void)sprl_status_frame(SPRL_ST_LOADING, 0, t + SPRL_ST_WAVE_MS, a2);
		CHECK(a2[1] == L[0] && a2[2] == L[1] && a2[3] == L[2]); /* moves left to right */
	}

	/* progress: floor(pct * 8 / 100) steady, Track1..4 then Play4..1 (bottom up);
	 * the next one breathes (here at its hold, 1000 ms, and dark, 2500 ms)
	 */
	CHECK(is(SPRL_ST_PROGRESS, 12, 1000, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 13, 2500, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 13, 1000, "ll......", true));
	CHECK(is(SPRL_ST_PROGRESS, 50, 2500, "llll....", true));
	CHECK(is(SPRL_ST_PROGRESS, 50, 1000, "llll...l", true));
	CHECK(is(SPRL_ST_PROGRESS, 63, 2500, "llll...l", true));
	CHECK(is(SPRL_ST_PROGRESS, 63, 1000, "llll..ll", true));
	CHECK(is(SPRL_ST_PROGRESS, 99, 2500, "llll.lll", true));
	CHECK(is(SPRL_ST_PROGRESS, 99, 1000, "llllllll", true));
	CHECK(is(SPRL_ST_PROGRESS, 100, 2500, "llllllll", true));
	CHECK(is(SPRL_ST_PROGRESS, 1000, 2500, "llllllll", true));
	/* monotonic: more pct never lights fewer steady LEDs, in bar order */
	static const int ord[8] = {0, 1, 2, 3, 7, 6, 5, 4};

	for (uint32_t p = 0, prev = 0; p <= 100; p++) {
		uint32_t n = 0;

		(void)sprl_status_frame(SPRL_ST_PROGRESS, p, 2500, L);
		while (n < 8 && L[ord[n]]) {
			n++;
		}
		CHECK(n >= prev && n == p * 8 / 100);
		prev = n;
	}

	/* ready: all 8 full at 0, fading down, over at 400 ms with everything off */
	CHECK(is(SPRL_ST_READY, 0, 0, "FFFFFFFF", true));
	uint8_t last = 255;

	for (uint32_t t = 0; t < SPRL_ST_READY_MS; t += SPRL_ST_FRAME_MS) {
		CHECK(sprl_status_frame(SPRL_ST_READY, 0, t, L));
		CHECK(L[0] <= last && memcmp(L, L + 1, 7) == 0);
		last = L[0];
	}
	CHECK(last > 0 && last < 32);
	CHECK(is(SPRL_ST_READY, 0, SPRL_ST_READY_MS, "........", false));
	CHECK(is(SPRL_ST_READY, 0, 100000, "........", false));

	/* error: Track row = code in binary, Track1 = 8 .. Track4 = 1, full and steady;
	 * the Play row blinks full, 250 ms on / 250 off
	 */
	CHECK(is(SPRL_ST_ERROR, 1, 0, "...FFFFF", true));
	CHECK(is(SPRL_ST_ERROR, 1, 250, "...F....", true));
	CHECK(is(SPRL_ST_ERROR, 2, 0, "..F.FFFF", true));
	CHECK(is(SPRL_ST_ERROR, 3, 250, "..FF....", true));
	CHECK(is(SPRL_ST_ERROR, 5, 0, ".F.FFFFF", true));
	CHECK(is(SPRL_ST_ERROR, 8, 0, "F...FFFF", true));
	CHECK(is(SPRL_ST_ERROR, 15, 500, "FFFFFFFF", true));
	CHECK(is(SPRL_ST_ERROR, 0, 250, "FFFF....", true));  /* out of range = 15 */
	CHECK(is(SPRL_ST_ERROR, 16, 250, "FFFF....", true));
	for (uint32_t c = 1; c <= 15; c++) { /* each code reads back from the Track row */
		uint32_t got = 0;

		(void)sprl_status_frame(SPRL_ST_ERROR, c, SPRL_ST_ERR_MS, L);
		for (int i = 0; i < 4; i++) {
			got = got << 1 | (L[i] != 0);
		}
		CHECK(got == c);
	}

	/* no pattern looks like another at any time: loading never lights the Play row or
	 * goes above low, error always lights a Track LED at full, progress never full
	 */
	for (uint32_t t = 0; t < 5000; t += 5) {
		(void)sprl_status_frame(SPRL_ST_LOADING, 0, t, L);
		CHECK(!L[4] && !L[5] && !L[6] && !L[7]);
		CHECK(L[0] <= SPRL_ST_LOW && L[1] <= SPRL_ST_LOW && L[2] <= SPRL_ST_LOW &&
		      L[3] <= SPRL_ST_LOW && (L[0] | L[1] | L[2] | L[3]));
		for (uint32_t p = 0; p <= 100; p += 25) {
			(void)sprl_status_frame(SPRL_ST_PROGRESS, p, t, L);
			CHECK(memchr(L, SPRL_ST_FULL, 8) == NULL);
		}
		(void)sprl_status_frame(SPRL_ST_ERROR, 1 + t % 15, t, L);
		CHECK(memchr(L, SPRL_ST_FULL, 4) != NULL);
	}

	printf("status: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails != 0;
}
