/*
 * Status patterns (CONTRACTS §13). Pure C: built into the launcher, the SDK status thread
 * and the host test (tests/test_status.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <sprl/status.h>

/* bar order: Track1..4 left to right, then the Play column bottom up (Play4..Play1) */
static const uint8_t bar[8] = {0, 1, 2, 3, 7, 6, 5, 4};

/* 0..full: eased fade up, hold at full (what a lit bar LED shows), eased fade down, dark */
static uint8_t breath(uint32_t t)
{
	uint32_t ph = t % SPRL_ST_BREATH_MS, x;

	if (ph < SPRL_ST_UP_MS) {
		x = ph * 1024u / SPRL_ST_UP_MS;
	} else if (ph < SPRL_ST_UP_MS + SPRL_ST_HOLD_MS) {
		return SPRL_ST_FULL;
	} else if ((ph -= SPRL_ST_UP_MS + SPRL_ST_HOLD_MS) < SPRL_ST_DOWN_MS) {
		x = 1024u - ph * 1024u / SPRL_ST_DOWN_MS;
	} else {
		return 0;
	}
	x = x * x * (3u * 1024u - 2u * x) >> 20; /* smoothstep, 0..1024 */
	return (uint8_t)((x * x >> 10) * SPRL_ST_FULL >> 10); /* squared: even to the eye */
}

bool sprl_status_frame(int state, uint32_t arg, uint32_t t, uint8_t lvl[8])
{
	memset(lvl, 0, 8);
	switch (state) {
	case SPRL_ST_LOADING: /* a breathing wave along the Track row, left to right, forever */
		arg = 40; /* = progress 3 of 8 + the next: the 4 Track LEDs, the same wave */
		/* fall through */
	case SPRL_ST_PROGRESS: { /* the lit part of the bar breathes as a wave along the bar */
		uint32_t n = (arg > 100 ? 100 : arg) * 8 / 100 + 1; /* + the next one */

		for (uint32_t i = 0; i < n && i < 8; i++) { /* each LED behind the one before it */
			lvl[bar[i]] = breath(t + (7 - i) * SPRL_ST_WAVE_MS);
		}
		return true;
	}
	case SPRL_ST_READY: /* all 8 full, fading to off */
		if (t >= SPRL_ST_READY_MS) {
			return false;
		}
		memset(lvl, (int)(SPRL_ST_FULL * (SPRL_ST_READY_MS - t) / SPRL_ST_READY_MS), 8);
		return true;
	case SPRL_ST_ERROR: { /* Track row = code in binary (Track1 = 8 .. Track4 = 1), full;
			       * Play row blinks full, all four together */
		uint32_t code = (arg >= 1 && arg <= 15) ? arg : 15;
		uint8_t play = (t / SPRL_ST_ERR_MS) % 2 == 0 ? SPRL_ST_FULL : 0;

		for (uint32_t i = 0; i < 4; i++) {
			lvl[i] = (code & (8u >> i)) ? SPRL_ST_FULL : 0;
			lvl[4 + i] = play;
		}
		return true;
	}
	default:
		return false;
	}
}
