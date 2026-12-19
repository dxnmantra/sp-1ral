/*
 * sp-1ral template app: status patterns while it "loads", hello log, handoff dump, LED
 * heartbeat. Safety kit (WDT, fatal->reboot, Function 3 s -> power off, Track1+4 ->
 * launcher) runs on its own; nothing to call.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>
#include <sprl/sprl.h>
#include <sprl/status.h>

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(DT_ALIAS(led0)); /* Play 1 */

/* Stand-in for real work (reading a song, filling buffers): status calls around it. */
static void load(void)
{
	sprl_status_loading(); /* no known end yet */
	k_msleep(600);
	for (uint32_t pct = 0; pct <= 100; pct += 10) {
		sprl_status_progress(pct); /* known end: the bar */
		k_msleep(100);
	}
	/* On a failure: sprl_status_error(SPRL_ERR_NOIMAGE) (or SPRL_ERR_APP + n) instead. */
	sprl_status_ready(); /* the confirm; the LEDs are ours again when it returns */
}

int main(void)
{
	struct sprl_handoff h;
	bool valid = sprl_handoff_read(&h);

	LOG_INF("hello from sp-1ral template");
	LOG_INF("RESETREAS at boot: 0x%08x", sprl_reset_reason());
	LOG_INF("handoff %s: request=%u slot=0x%08x boot_reason=0x%08x boot_count=%u",
		valid ? "valid" : "empty", h.request, h.image_slot, h.boot_reason, h.boot_count);

	load();

	for (bool on = true;; on = !on) {
		/* sprl_led_set: the kit's LED lock (its exit ack writes the LEDs too) */
		(void)sprl_led_set(&led, on ? led.period / 8 : 0);
		k_msleep(on ? 100 : 900);
	}
	return 0;
}
