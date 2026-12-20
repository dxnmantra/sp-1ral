/*
 * The kit's key gestures (gesture.h). Times are 32-bit ms; differences wrap safely.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "gesture.h"

#define EXIT_COMBO 0x09u /* Track1 + Track4 */
#define BOTH_VOLS  0x03u
enum { IDLE, HOLD, ARMED };

void z_sprl_gesture_init(struct z_sprl_gesture *g, uint32_t exit_hold_ms,
			 uint32_t restart_hold_ms)
{
	*g = (struct z_sprl_gesture){.exit_hold_ms = exit_hold_ms,
				     .restart_hold_ms = restart_hold_ms};
}

static void exit_track(struct z_sprl_gesture *g, uint32_t now)
{
	if (g->tracks == EXIT_COMBO && !g->exit_off) {
		if (g->ex == IDLE) {
			g->ex = HOLD;
			g->ex_t = now;
		}
	} else {
		g->ex = IDLE;
	}
}

void z_sprl_gesture_key(struct z_sprl_gesture *g, uint32_t now, int key, bool down)
{
	if (key <= Z_GS_T4) {
		uint8_t bit = (uint8_t)(1u << key);

		g->tracks = down ? g->tracks | bit : g->tracks & ~bit;
		if (g->ex == ARMED) {
			if (down && key != Z_GS_T1 && key != Z_GS_T4) {
				g->ex = IDLE; /* another key: canceled */
			} else if (g->tracks == 0) {
				g->ex = IDLE;
				if (g->req == Z_GS_REQ_NONE) {
					g->req = Z_GS_REQ_EXIT;
				}
			}
		} else {
			exit_track(g, now);
		}
		return;
	}
	if (down && g->ex == ARMED) {
		g->ex = IDLE; /* any other key during the acknowledgment cancels */
	}
	if ((key != Z_GS_VOLUP && key != Z_GS_VOLDN) || g->restart_hold_ms == 0) {
		return;
	}
	uint8_t bit = key == Z_GS_VOLUP ? 1u : 2u;

	g->vols = down ? g->vols | bit : g->vols & ~bit;
	if (g->vols == BOTH_VOLS) {
		if (g->rs == IDLE) {
			g->rs = HOLD;
			g->rs_t = now;
		}
	} else if (g->rs == HOLD) {
		g->rs = IDLE; /* one key up before the hold time: canceled */
	} else if (g->rs == ARMED && g->vols == 0) {
		g->rs = IDLE;
		g->req = Z_GS_REQ_RESTART; /* wins over a pending exit request */
	}
}

void z_sprl_gesture_exit_enable(struct z_sprl_gesture *g, uint32_t now, bool on)
{
	g->exit_off = !on;
	if (!on) {
		g->ex = IDLE; /* a pending hold or an acknowledgment: canceled */
	} else if (g->ex == IDLE) {
		exit_track(g, now); /* 1+4 already held: the hold starts now */
	}
}

void z_sprl_gesture_tick(struct z_sprl_gesture *g, uint32_t now)
{
	if (g->ex == HOLD && now - g->ex_t >= g->exit_hold_ms) {
		g->ex = ARMED;
		g->ex_t = now;
	} else if (g->ex == ARMED && now - g->ex_t >= Z_GS_RELEASE_MAX_MS) {
		g->ex = IDLE;
	}
	if (g->rs == HOLD && now - g->rs_t >= g->restart_hold_ms) {
		g->rs = ARMED;
		g->rs_t = now;
	} else if (g->rs == ARMED && now - g->rs_t >= Z_GS_RELEASE_MAX_MS) {
		g->rs = IDLE;
	}
}

static uint32_t until(uint32_t now, uint32_t t0, uint32_t ms)
{
	uint32_t d = now - t0;

	return d >= ms ? 0 : ms - d;
}

uint32_t z_sprl_gesture_next(const struct z_sprl_gesture *g, uint32_t now)
{
	uint32_t n = UINT32_MAX, d;

	if (g->ex == HOLD) {
		n = until(now, g->ex_t, g->exit_hold_ms);
	} else if (g->ex == ARMED) {
		n = until(now, g->ex_t, Z_GS_RELEASE_MAX_MS);
	}
	if (g->rs == HOLD) {
		uint32_t held = now - g->rs_t;

		d = held < Z_GS_BLINK_FROM_MS
			    ? Z_GS_BLINK_FROM_MS - held
			    : Z_GS_BLINK_HALF_MS - (held - Z_GS_BLINK_FROM_MS) % Z_GS_BLINK_HALF_MS;
		n = d < n ? d : n;
		d = until(now, g->rs_t, g->restart_hold_ms);
		n = d < n ? d : n;
	} else if (g->rs == ARMED) {
		d = until(now, g->rs_t, Z_GS_RELEASE_MAX_MS);
		n = d < n ? d : n;
	}
	return n;
}

int z_sprl_gesture_leds(const struct z_sprl_gesture *g, uint32_t now)
{
	if (g->rs == ARMED) {
		return Z_GS_LED_FULL;
	}
	if (g->rs == HOLD && now - g->rs_t >= Z_GS_BLINK_FROM_MS) {
		return ((now - g->rs_t - Z_GS_BLINK_FROM_MS) / Z_GS_BLINK_HALF_MS) & 1u
			       ? Z_GS_LED_OFF
			       : Z_GS_LED_FULL;
	}
	return g->ex == ARMED ? Z_GS_LED_HALF : Z_GS_LED_APP;
}

bool z_sprl_gesture_busy(const struct z_sprl_gesture *g)
{
	return g->ex != IDLE || g->rs != IDLE;
}

int z_sprl_gesture_take(struct z_sprl_gesture *g)
{
	int r = g->req;

	g->req = Z_GS_REQ_NONE;
	return r;
}

bool z_sprl_deadman_tick(struct z_sprl_deadman *d, uint32_t now, bool down, bool defer,
			 uint32_t hold_ms, uint32_t max_ms)
{
	if (d->dead) {
		return true;
	}
	if (down && !d->was_down) {
		d->since = d->from = now;
	} else if (down && defer) {
		d->from = now;
	}
	d->was_down = down;
	d->dead = down && (now - d->from >= hold_ms || now - d->since >= max_ms);
	return d->dead;
}
