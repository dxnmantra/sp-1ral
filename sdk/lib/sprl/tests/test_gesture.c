/*
 * Host test for gesture.c: the Track1+Track4 exit with its run-time gate
 * (sprl_exit_enable), the vol+ & vol- restart and the Function dead-man with its deferral.
 * Run: sdk/lib/sprl/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include "../gesture.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

static struct z_sprl_gesture g;
static uint32_t now;
static int reqs[3];

/* Run to `t` in 1 ms steps, honoring next() as the kit's work item would. */
static void run_to(uint32_t t)
{
	while (now < t) {
		now++;
		z_sprl_gesture_tick(&g, now);
		reqs[z_sprl_gesture_take(&g)]++;
	}
}

static void key(int k, bool down)
{
	z_sprl_gesture_key(&g, now, k, down);
	reqs[z_sprl_gesture_take(&g)]++;
}

static void reset(bool restart)
{
	z_sprl_gesture_init(&g, 1200, restart ? 2000 : 0);
	now = 1000;
	reqs[0] = reqs[1] = reqs[2] = 0;
}

static void exit_cases(void)
{
	/* enabled: armed at 1200 ms, exit at release */
	reset(true);
	key(Z_GS_T1, true);
	key(Z_GS_T4, true);
	run_to(1000 + 1199);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	CHECK(z_sprl_gesture_next(&g, now) == 1);
	run_to(1000 + 1200);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_HALF);
	key(Z_GS_T1, false);
	CHECK(reqs[Z_GS_REQ_EXIT] == 0);
	key(Z_GS_T4, false);
	CHECK(reqs[Z_GS_REQ_EXIT] == 1);
	CHECK(!z_sprl_gesture_busy(&g));

	/* disabled: 1+4 held 60 s never arms */
	reset(true);
	z_sprl_gesture_exit_enable(&g, now, false);
	key(Z_GS_T1, true);
	key(Z_GS_T4, true);
	run_to(1000 + 60000);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	CHECK(!z_sprl_gesture_busy(&g));
	CHECK(z_sprl_gesture_next(&g, now) == UINT32_MAX);
	/* enable while held: the hold starts at the enable, no instant exit */
	z_sprl_gesture_exit_enable(&g, now, true);
	uint32_t en = now;

	run_to(en + 1199);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	run_to(en + 1200);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_HALF);
	/* disable during the acknowledgment cancels; the release then exits nothing */
	z_sprl_gesture_exit_enable(&g, now, false);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	key(Z_GS_T1, false);
	key(Z_GS_T4, false);
	CHECK(reqs[Z_GS_REQ_EXIT] == 0);

	/* disable during the hold cancels it */
	reset(false);
	key(Z_GS_T1, true);
	key(Z_GS_T4, true);
	run_to(1000 + 600);
	z_sprl_gesture_exit_enable(&g, now, false);
	z_sprl_gesture_exit_enable(&g, now, true); /* re-enabled: a fresh 1200 ms */
	run_to(1000 + 1700);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	run_to(1000 + 1800);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_HALF);
	/* another key during the acknowledgment cancels */
	key(Z_GS_VOLUP, true);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	key(Z_GS_T1, false);
	key(Z_GS_T4, false);
	CHECK(reqs[Z_GS_REQ_EXIT] == 0);

	/* armed, never released: canceled after 10 s */
	reset(false);
	key(Z_GS_T1, true);
	key(Z_GS_T4, true);
	run_to(1000 + 1200 + Z_GS_RELEASE_MAX_MS);
	CHECK(!z_sprl_gesture_busy(&g));
	key(Z_GS_T1, false);
	key(Z_GS_T4, false);
	CHECK(reqs[Z_GS_REQ_EXIT] == 0);
}

static void restart_cases(void)
{
	/* 2 s: countdown blink from 0.5 s at 4 Hz, full at 2 s, restart once both are up */
	reset(true);
	z_sprl_gesture_exit_enable(&g, now, false); /* the exit gate does not touch it */
	key(Z_GS_VOLUP, true);
	key(Z_GS_VOLDN, true);
	run_to(1000 + 499);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);
	CHECK(z_sprl_gesture_busy(&g));
	run_to(1000 + 500);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_FULL);
	run_to(1000 + 625);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_OFF);
	CHECK(z_sprl_gesture_next(&g, now) == 125);
	run_to(1000 + 1999);
	CHECK(reqs[Z_GS_REQ_RESTART] == 0);
	run_to(1000 + 2000);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_FULL);
	key(Z_GS_VOLUP, false);
	CHECK(reqs[Z_GS_REQ_RESTART] == 0);
	key(Z_GS_VOLDN, false);
	CHECK(reqs[Z_GS_REQ_RESTART] == 1);

	/* 1.9 s: nothing */
	reset(true);
	key(Z_GS_VOLUP, true);
	key(Z_GS_VOLDN, true);
	run_to(1000 + 1900);
	key(Z_GS_VOLUP, false);
	key(Z_GS_VOLDN, false);
	run_to(1000 + 5000);
	CHECK(reqs[Z_GS_REQ_RESTART] == 0);
	CHECK(z_sprl_gesture_leds(&g, now) == Z_GS_LED_APP);

	/* one key up mid-hold cancels; pressing it again starts a fresh 2 s */
	reset(true);
	key(Z_GS_VOLUP, true);
	key(Z_GS_VOLDN, true);
	run_to(1000 + 1500);
	key(Z_GS_VOLDN, false);
	key(Z_GS_VOLDN, true);
	run_to(1000 + 1500 + 1999);
	CHECK(z_sprl_gesture_leds(&g, now) != Z_GS_LED_APP); /* counting down again */
	key(Z_GS_VOLDN, false);
	key(Z_GS_VOLUP, false);
	CHECK(reqs[Z_GS_REQ_RESTART] == 0);

	/* a single vol key never arms */
	reset(true);
	key(Z_GS_VOLUP, true);
	run_to(1000 + 60000);
	key(Z_GS_VOLUP, false);
	key(Z_GS_VOLDN, true);
	run_to(1000 + 120000);
	key(Z_GS_VOLDN, false);
	CHECK(reqs[Z_GS_REQ_RESTART] == 0);
	CHECK(!z_sprl_gesture_busy(&g));

	/* other keys (Track, Play, Function) during the hold do not cancel it */
	reset(true);
	key(Z_GS_T2, true);
	key(Z_GS_VOLUP, true);
	key(Z_GS_VOLDN, true);
	key(Z_GS_OTHER, true);
	run_to(1000 + 2000);
	key(Z_GS_VOLUP, false);
	key(Z_GS_VOLDN, false);
	CHECK(reqs[Z_GS_REQ_RESTART] == 1);

	/* restart_hold_ms 0 (CONFIG_SPRL_RESTART_KEY=n): the pair does nothing */
	reset(false);
	key(Z_GS_VOLUP, true);
	key(Z_GS_VOLDN, true);
	run_to(1000 + 5000);
	key(Z_GS_VOLUP, false);
	key(Z_GS_VOLDN, false);
	CHECK(reqs[Z_GS_REQ_RESTART] == 0 && !z_sprl_gesture_busy(&g));
}

/* The dead-man as the kit's timer runs it: a 500 ms tick, 30 s hold, 120 s cap. */
static struct z_sprl_deadman dm;
static uint32_t dm_now;
static bool dm_pending;

/* Tick to `t` with Function `down`; the time it latched, or 0. */
static uint32_t dm_run(uint32_t t, bool down)
{
	while (dm_now < t) {
		dm_now += 500;
		if (z_sprl_deadman_tick(&dm, dm_now, down, dm_pending, 30000, 120000)) {
			return dm_now;
		}
		dm_pending = false;
	}
	return 0;
}

static void dm_reset(uint32_t at)
{
	dm = (struct z_sprl_deadman){0};
	dm_now = at;
	dm_pending = false;
}

static void deadman_cases(void)
{
	/* no deferral: latched 30 s after the tick that saw Function down (1500), not a tick
	 * before; latched for good
	 */
	dm_reset(1000);
	CHECK(dm_run(31000, true) == 0);
	CHECK(dm_run(40000, true) == 31500);
	CHECK(z_sprl_deadman_tick(&dm, 50000, false, false, 30000, 120000));
	CHECK(z_sprl_deadman_tick(&dm, 50500, true, true, 30000, 120000));

	/* never held, or held 29.5 s at a time: nothing */
	dm_reset(1000);
	CHECK(dm_run(200000, false) == 0);
	for (int i = 0; i < 10; i++) {
		CHECK(dm_run(dm_now + 29500, true) == 0);
		CHECK(dm_run(dm_now + 500, false) == 0);
	}

	/* a deferral restarts the 30 s count: at 20 s -> latched at 20.5 + 30 s */
	dm_reset(0);
	CHECK(dm_run(20000, true) == 0);
	dm_pending = true;
	CHECK(dm_run(50000, true) == 0);
	CHECK(dm_run(60000, true) == 50500);

	/* deferred every 10 s: the cap, 120 s after Function went down (first tick at 500) */
	dm_reset(0);
	for (uint32_t t = 10000; t <= 120000; t += 10000) {
		CHECK(dm_run(t, true) == 0);
		dm_pending = true;
	}
	CHECK(dm_run(200000, true) == 120500);

	/* deferred at every tick (a loop): still the cap */
	dm_reset(0);
	uint32_t at = 0;

	while (!at && dm_now < 200000) {
		dm_pending = true;
		at = dm_run(dm_now + 500, true);
	}
	CHECK(at == 120500);

	/* release resets both counts: 100 s deferred, up one tick, then the plain 30 s */
	dm_reset(0);
	for (uint32_t t = 10000; t <= 100000; t += 10000) {
		CHECK(dm_run(t, true) == 0);
		dm_pending = true;
	}
	CHECK(dm_run(100500, false) == 0);
	CHECK(dm_run(130500, true) == 0);
	CHECK(dm_run(140000, true) == 131000);

	/* deferred while Function is up: nothing carried into the hold */
	dm_reset(0);
	for (uint32_t t = 500; t <= 20000; t += 500) {
		dm_pending = true;
		CHECK(dm_run(t, false) == 0);
	}
	dm_pending = true;
	CHECK(dm_run(50000, true) == 0);
	CHECK(dm_run(60000, true) == 50500);

	/* the 32-bit ms clock wraps mid-hold */
	dm_reset(0xFFFFFFFFu - 9999u);
	CHECK(dm_run(0xFFFFFFFFu - 499u, true) == 0);
	dm_now = 0xFFFFFFFFu - 499u;
	CHECK(!z_sprl_deadman_tick(&dm, dm_now + 500u, true, false, 30000, 120000));
	CHECK(!z_sprl_deadman_tick(&dm, dm_now + 20500u, true, false, 30000, 120000));
	CHECK(z_sprl_deadman_tick(&dm, dm_now + 21000u, true, false, 30000, 120000));
}

int main(void)
{
	exit_cases();
	restart_cases();
	deadman_cases();
	printf("test_gesture: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
