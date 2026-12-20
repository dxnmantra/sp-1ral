/*
 * Internal (safety.c, tests/test_gesture.c): the kit's key gestures as a plain state machine,
 * fed with key changes and the time, so the host tests can drive it. Pure C, no Zephyr.
 *
 *  - exit: exactly Track1+Track4 held exit_hold_ms -> acknowledgment (LEDs half) -> every
 *    Track key up -> exit. Any other key pressed during the acknowledgment, or no release
 *    within 10 s, cancels. Gated by sprl_exit_enable(): while off the hold never arms.
 *  - restart (restart_key): vol+ & vol- held restart_hold_ms -> LEDs full -> both up ->
 *    restart. Either key up before cancels; never gated, nothing turns it off at run time.
 *    From 500 ms held the LEDs blink at 4 Hz (countdown).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_GESTURE_H_
#define SPRL_GESTURE_H_
#include <stdbool.h>
#include <stdint.h>

/* key ids (the caller maps input codes) */
enum { Z_GS_T1, Z_GS_T2, Z_GS_T3, Z_GS_T4, Z_GS_VOLUP, Z_GS_VOLDN, Z_GS_OTHER };

/* LEDs the kit draws (overrides the app), z_sprl_gesture_leds() */
enum { Z_GS_LED_APP, Z_GS_LED_HALF, Z_GS_LED_FULL, Z_GS_LED_OFF };

/* requests, z_sprl_gesture_take() */
enum { Z_GS_REQ_NONE, Z_GS_REQ_EXIT, Z_GS_REQ_RESTART };

#define Z_GS_RELEASE_MAX_MS 10000u /* armed, keys never released: cancel */
#define Z_GS_BLINK_FROM_MS  500u
#define Z_GS_BLINK_HALF_MS  125u   /* 4 Hz */

struct z_sprl_gesture {
	uint32_t exit_hold_ms, restart_hold_ms; /* restart_hold_ms 0 = no restart key */
	uint8_t tracks;                         /* bit n: Track n+1 down */
	uint8_t vols;                           /* bit 0 vol+, bit 1 vol- */
	bool exit_off;
	uint8_t ex, rs; /* 0 idle, 1 holding, 2 armed */
	uint8_t req;
	uint32_t ex_t, rs_t;
};

void z_sprl_gesture_init(struct z_sprl_gesture *g, uint32_t exit_hold_ms,
			 uint32_t restart_hold_ms);
void z_sprl_gesture_key(struct z_sprl_gesture *g, uint32_t now, int key, bool down);
void z_sprl_gesture_exit_enable(struct z_sprl_gesture *g, uint32_t now, bool on);
/* Advance timers to `now`. */
void z_sprl_gesture_tick(struct z_sprl_gesture *g, uint32_t now);
/* ms until the next tick is due (blink edges included), or UINT32_MAX. */
uint32_t z_sprl_gesture_next(const struct z_sprl_gesture *g, uint32_t now);
int z_sprl_gesture_leds(const struct z_sprl_gesture *g, uint32_t now);
/* A gesture in progress (the kit feeds past late app channels for it). */
bool z_sprl_gesture_busy(const struct z_sprl_gesture *g);
/* The pending request, cleared. */
int z_sprl_gesture_take(struct z_sprl_gesture *g);

/* Dead-man: Function held hold_ms with no deferral, or max_ms whatever was deferred ->
 * latched. One call per timer tick, ISR state only. down: Function as the ISR reads it;
 * defer: sprl_deadman_defer() ran since the last tick (it restarts the hold_ms count, only
 * while Function is down, and never moves the max_ms count). Function up resets both counts.
 */
struct z_sprl_deadman {
	bool dead, was_down;
	uint32_t since, from; /* Function went down; the hold_ms count restarted */
};

bool z_sprl_deadman_tick(struct z_sprl_deadman *d, uint32_t now, bool down, bool defer,
			 uint32_t hold_ms, uint32_t max_ms);

#endif /* SPRL_GESTURE_H_ */
