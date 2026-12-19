/*
 * Status patterns (CONTRACTS §13). Pure C: built into the launcher, the SDK status thread
 * and the host test (tests/test_status.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <sprl/status.h>

bool sprl_status_frame(int state, uint32_t arg, uint32_t t, uint8_t lvl[8])
{
	memset(lvl, 0, 8);
	switch (state) {
	case SPRL_ST_LOADING: /* one dim dot walks the Track row, left to right, again */
		lvl[(t / SPRL_ST_STEP_MS) % 4] = SPRL_ST_LOW;
		return true;
	case SPRL_ST_PROGRESS: { /* a dim bar Track1..4, Play1..4; the next LED blinks */
		uint32_t n = (arg > 100 ? 100 : arg) * 8 / 100;

		for (uint32_t i = 0; i < n; i++) {
			lvl[i] = SPRL_ST_LOW;
		}
		if (n < 8 && (t / SPRL_ST_BLINK_MS) % 2 == 0) {
			lvl[n] = SPRL_ST_LOW;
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
