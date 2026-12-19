/*
 * Status API (sprl/status.h, CONFIG_SPRL_STATUS): one lowest-priority thread draws the
 * pattern generator's frames. It sleeps until the first status call, so an app that never
 * calls one keeps its LEDs untouched.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/sys/printk.h>
#include <sprl/sprl.h>
#include <sprl/status.h>

/* Contract order (CONTRACTS §13), by sp1.dts label as the launcher does. */
static const struct pwm_dt_spec leds[8] = {
	PWM_DT_SPEC_GET(DT_NODELABEL(led_track_1)), PWM_DT_SPEC_GET(DT_NODELABEL(led_track_2)),
	PWM_DT_SPEC_GET(DT_NODELABEL(led_track_3)), PWM_DT_SPEC_GET(DT_NODELABEL(led_track_4)),
	PWM_DT_SPEC_GET(DT_NODELABEL(led_play_1)),  PWM_DT_SPEC_GET(DT_NODELABEL(led_play_2)),
	PWM_DT_SPEC_GET(DT_NODELABEL(led_play_3)),  PWM_DT_SPEC_GET(DT_NODELABEL(led_play_4)),
};

static struct k_spinlock lock;
static int st_state = SPRL_ST_OFF;
static uint32_t st_arg, st_t0;
static K_SEM_DEFINE(wake, 0, 1);
static K_SEM_DEFINE(ready_done, 0, 1);

static void set(int state, uint32_t arg)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	/* progress updates keep the blink phase; a new state starts at t = 0 */
	if (state != st_state || state != SPRL_ST_PROGRESS) {
		st_t0 = k_uptime_get_32();
	}
	st_state = state;
	st_arg = arg;
	k_spin_unlock(&lock, key);
	k_sem_give(&wake);
}

void sprl_status_loading(void)
{
	set(SPRL_ST_LOADING, 0);
}

void sprl_status_progress(uint32_t pct)
{
	set(SPRL_ST_PROGRESS, pct);
}

void sprl_status_error(uint32_t code)
{
	printk("sprl: error %u\n", (code >= 1 && code <= 15) ? code : 15u);
	set(SPRL_ST_ERROR, code);
}

void sprl_status_off(void)
{
	set(SPRL_ST_OFF, 0);
}

void sprl_status_ready(void)
{
	k_sem_reset(&ready_done);
	set(SPRL_ST_READY, 0);
	if (!k_is_in_isr()) {
		/* the caller sleeps, so the thread runs even if the caller outranks it */
		(void)k_sem_take(&ready_done, K_MSEC(SPRL_ST_READY_MS + 500));
	}
}

static void run(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		uint16_t shown[8]; /* written levels; 0xFFFF = unknown (the app's) */

		(void)k_sem_take(&wake, K_FOREVER);
		memset(shown, 0xFF, sizeof(shown));
		for (;;) {
			uint8_t lvl[8];
			k_spinlock_key_t key = k_spin_lock(&lock);
			int state = st_state;
			uint32_t arg = st_arg, t = k_uptime_get_32() - st_t0;

			k_spin_unlock(&lock, key);
			bool more = sprl_status_frame(state, arg, t, lvl);

			for (int i = 0; i < 8; i++) {
				/* only changes; -EBUSY while the kit draws (exit ack,
				 * power-off): it wins, retried next frame
				 */
				if (shown[i] != lvl[i] &&
				    sprl_led_set(&leds[i], (uint32_t)((uint64_t)leds[i].period *
								      lvl[i] / SPRL_ST_FULL)) == 0) {
					shown[i] = lvl[i];
				}
			}
			if (!more) {
				if (state == SPRL_ST_READY) {
					k_sem_give(&ready_done);
				}
				break; /* LEDs off; the app's until the next status call */
			}
			(void)k_sem_take(&wake, K_MSEC(SPRL_ST_FRAME_MS));
		}
	}
}

/* ponytail: lowest preemptible priority; a never-blocking loader freezes the frames. */
K_THREAD_DEFINE(sprl_status_tid, 768, run, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
		0);
