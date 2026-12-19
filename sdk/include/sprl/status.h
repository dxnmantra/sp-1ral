/*
 * sp-1ral status patterns (CONTRACTS §13): loading, progress, ready, error code.
 * One look on the 8 LEDs for the launcher, every app and every mod.
 *
 * Runtime API (CONFIG_SPRL_STATUS, opt-in): a low-priority thread draws the pattern until
 * the app calls sprl_status_ready() or sprl_status_off(); then the LEDs are the app's
 * again. It draws through sprl_led_set(), so the kit's exit acknowledgment and power-off
 * still win. It only runs when nothing above it is runnable: a loader that never blocks
 * or sleeps freezes the animation (the WDT rules are unchanged).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_STATUS_H_
#define SPRL_STATUS_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes 1-15. 1-6 mean the same everywhere; 8-15 are the app's own. */
#define SPRL_ERR_IO      1 /* storage read/write failed (eMMC, internal flash) */
#define SPRL_ERR_NOIMAGE 2 /* nothing valid there (bad header, no image, no song) */
#define SPRL_ERR_CORRUPT 3 /* a hash or crc check failed */
#define SPRL_ERR_NOTAPP  4 /* not runnable here (no app tag, wrong ABI, bad mod) */
#define SPRL_ERR_NOCARD  5 /* no eMMC (init failed, too small) */
#define SPRL_ERR_NOMEM   6 /* out of RAM or space */
#define SPRL_ERR_APP     8 /* first app-defined code */

/* Show "loading" (no known end). Any context. */
void sprl_status_loading(void);
/* Show "loading" with progress, pct 0-100 (more = 100). Any context. */
void sprl_status_progress(uint32_t pct);
/* The short "ready" confirm, then LEDs off and the app owns them. Blocks for the confirm
 * (SPRL_ST_READY_MS) from a thread; from an ISR it only starts it.
 */
void sprl_status_ready(void);
/* Show error code (1-15; else 15) until the next status call, and log one console line
 * "sprl: error <code>". Any context.
 */
void sprl_status_error(uint32_t code);
/* Stop drawing now, LEDs off, no confirm (e.g. after an error the app handled). Any context. */
void sprl_status_off(void);

/* ---- the pattern generator (pure C; the launcher and the host tests use it too) ---- */

enum sprl_status_state {
	SPRL_ST_OFF,
	SPRL_ST_LOADING,  /* arg unused */
	SPRL_ST_PROGRESS, /* arg = pct */
	SPRL_ST_READY,
	SPRL_ST_ERROR,    /* arg = code */
};

#define SPRL_ST_LOW      32u  /* 1/8 of full: the launcher's "on" level */
#define SPRL_ST_FULL     255u
/* the breath every lit LED of loading / progress does, as a wave: up, hold at full, down, dark */
#define SPRL_ST_UP_MS    700u
#define SPRL_ST_HOLD_MS  1000u
#define SPRL_ST_DOWN_MS  700u
#define SPRL_ST_GAP_MS   300u
#define SPRL_ST_BREATH_MS (SPRL_ST_UP_MS + SPRL_ST_HOLD_MS + SPRL_ST_DOWN_MS + SPRL_ST_GAP_MS)
#define SPRL_ST_WAVE_MS  350u /* each LED's breath lags the one before it in the bar */
#define SPRL_ST_READY_MS 400u /* ready: all 8 fade from full to off */
#define SPRL_ST_ERR_MS   250u /* error: the Play row's on/off half-period */
#define SPRL_ST_FRAME_MS 25u  /* draw at least this often (the ready fade) */

/* Levels for the 8 LEDs (0-255; index 0-3 = Track1-4 left to right, 4-7 = Play1-4 top
 * down) t ms after the state began. false = the pattern is over (OFF; READY after
 * SPRL_ST_READY_MS): every level 0, stop drawing.
 */
bool sprl_status_frame(int state, uint32_t arg, uint32_t t, uint8_t lvl[8]);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_STATUS_H_ */
