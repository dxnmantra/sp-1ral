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

	/* loading: one dim dot walks Track1..4 every 150 ms, Play row dark */
	CHECK(is(SPRL_ST_LOADING, 0, 0, "l.......", true));
	CHECK(is(SPRL_ST_LOADING, 0, 149, "l.......", true));
	CHECK(is(SPRL_ST_LOADING, 0, 150, ".l......", true));
	CHECK(is(SPRL_ST_LOADING, 0, 450, "...l....", true));
	CHECK(is(SPRL_ST_LOADING, 0, 600, "l.......", true));
	CHECK(is(SPRL_ST_LOADING, 0, 0xFFFFFFFFu, "...l....", true)); /* no overflow at the top */

	/* progress: floor(pct * 8 / 100) steady, the next blinks 300 ms on / 300 off */
	CHECK(is(SPRL_ST_PROGRESS, 0, 0, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 0, 300, "........", true));
	CHECK(is(SPRL_ST_PROGRESS, 12, 0, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 13, 300, "l.......", true));
	CHECK(is(SPRL_ST_PROGRESS, 13, 0, "ll......", true));
	CHECK(is(SPRL_ST_PROGRESS, 50, 300, "llll....", true));
	CHECK(is(SPRL_ST_PROGRESS, 50, 600, "lllll...", true));
	CHECK(is(SPRL_ST_PROGRESS, 99, 300, "lllllll.", true));
	CHECK(is(SPRL_ST_PROGRESS, 100, 0, "llllllll", true));
	CHECK(is(SPRL_ST_PROGRESS, 100, 300, "llllllll", true));
	CHECK(is(SPRL_ST_PROGRESS, 1000, 300, "llllllll", true));
	/* monotonic: more pct never lights fewer steady LEDs */
	for (uint32_t p = 0, prev = 0; p <= 100; p++) {
		uint32_t n = 0;

		(void)sprl_status_frame(SPRL_ST_PROGRESS, p, SPRL_ST_BLINK_MS, L);
		while (n < 8 && L[n]) {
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
	 * more than one LED, error always lights a Track LED at full, progress never full
	 */
	for (uint32_t t = 0; t < 5000; t += 5) {
		int lit = 0;

		(void)sprl_status_frame(SPRL_ST_LOADING, 0, t, L);
		for (int i = 0; i < 8; i++) {
			lit += L[i] != 0;
		}
		CHECK(lit == 1 && !L[4] && !L[5] && !L[6] && !L[7]);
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
