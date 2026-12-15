/*
 * sp-1ral SDK hardware layer, SP-1 (nRF52840). Register code moved unchanged from
 * safety.c and handoff.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/devicetree.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>
#include <hal/nrf_wdt.h>
#include "hw.h"

/* CONTRACTS §2: nothing may link over the handoff block. */
BUILD_ASSERT(DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + DT_REG_SIZE(DT_CHOSEN(zephyr_sram)) <=
		     SPRL_HANDOFF_ADDR,
	     "zephyr,sram overlaps the handoff block; shrink sram0 to 0x3FF00");

uint32_t z_sprl_hw_resetreas_take(void)
{
	uint32_t r = nrf_power_resetreas_get(NRF_POWER);

	nrf_power_resetreas_clear(NRF_POWER, r);
	return r;
}

void z_sprl_hw_wdt_feed(void)
{
	if (!nrf_wdt_started_check(NRF_WDT)) {
		return;
	}
	for (int i = 0; i < NRF_WDT_CHANNEL_NUMBER; i++) {
		nrf_wdt_rr_register_t rr = (nrf_wdt_rr_register_t)i;

		if (nrf_wdt_reload_request_enable_check(NRF_WDT, rr)) {
			nrf_wdt_reload_request_set(NRF_WDT, rr);
		}
	}
}

uint8_t z_sprl_hw_gpregret2_get(void)
{
	return (uint8_t)nrf_power_gpregret_get(NRF_POWER, 1);
}

void z_sprl_hw_gpregret2_set(uint8_t val)
{
	nrf_power_gpregret_set(NRF_POWER, 1, val); /* index 1 = GPREGRET2 */
}

volatile struct sprl_handoff *z_sprl_hw_handoff(void)
{
	return SPRL_HANDOFF;
}

FUNC_NORETURN void z_sprl_hw_reboot(int why)
{
	ARG_UNUSED(why);
	nrf_power_resetreas_clear(NRF_POWER, UINT32_MAX);
	sys_reboot(SYS_REBOOT_COLD);
}

FUNC_NORETURN void z_sprl_hw_poweroff(void)
{
	nrf_power_resetreas_clear(NRF_POWER, UINT32_MAX);
	sys_poweroff();
}
