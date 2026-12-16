/*
 * sp-1ral template app: LED heartbeat, hello log, handoff dump.
 * Safety kit (WDT, fatal->reboot, Function 3 s -> power off, Track1+4 -> launcher)
 * runs on its own; nothing to call.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>
#include <sprl/sprl.h>

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(DT_ALIAS(led0)); /* Play 1 */

int main(void)
{
	struct sprl_handoff h;
	bool valid = sprl_handoff_read(&h);

	LOG_INF("hello from sp-1ral template");
	LOG_INF("RESETREAS at boot: 0x%08x", sprl_reset_reason());
	LOG_INF("handoff %s: request=%u slot=0x%08x boot_reason=0x%08x boot_count=%u",
		valid ? "valid" : "empty", h.request, h.image_slot, h.boot_reason, h.boot_count);

	for (bool on = true;; on = !on) {
		/* sprl_led_set: the kit's LED lock (its exit ack writes the LEDs too) */
		(void)sprl_led_set(&led, on ? led.period / 8 : 0);
		k_msleep(on ? 100 : 900);
	}
	return 0;
}
