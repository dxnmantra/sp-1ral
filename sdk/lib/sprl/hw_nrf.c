/*
 * sp-1ral SDK hardware layer, SP-1 (nRF52840). Register code moved unchanged from
 * safety.c and handoff.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>
#include <hal/nrf_wdt.h>
#include <hal/nrf_gpio.h>
#include <soc_nrf_common.h>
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

/* Raw registers, so it works with every thread and driver stuck. Function reads "pressed"
 * whenever the button rail P1.10 is down (U1, 2026-12-16), so only a driven-high rail and
 * a connected P0.27 input count.
 */
bool z_sprl_hw_fn_down(void)
{
	const uint32_t rail = NRF_DT_GPIOS_TO_PSEL(DT_NODELABEL(btn_com_reg), enable_gpios);
	const uint32_t fn = NRF_DT_GPIOS_TO_PSEL(DT_NODELABEL(button_fnc), gpios);

	return nrf_gpio_pin_dir_get(rail) == NRF_GPIO_PIN_DIR_OUTPUT &&
	       nrf_gpio_pin_out_read(rail) &&
	       nrf_gpio_pin_input_get(fn) == NRF_GPIO_PIN_INPUT_CONNECT &&
	       !nrf_gpio_pin_read(fn); /* active low */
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

/* Pulling the USB plug wakes SYSTEM_OFF with RESETREAS = VBUS alone, and no USB power by the time
 * the app starts (U1, 2026-12-16). Then it was the unplug, not a plug-in: back to SYSTEM_OFF with
 * the same wake setup as sprl_poweroff() (button rail high, Function sense low). Before the
 * kernel: raw registers, nothing else is up yet.
 */
void z_sprl_hw_false_usb_wake(void)
{
	const uint32_t resetreas = nrf_power_resetreas_get(NRF_POWER);

	const uint32_t rail = NRF_DT_GPIOS_TO_PSEL(DT_NODELABEL(btn_com_reg), enable_gpios);
	const uint32_t fn = NRF_DT_GPIOS_TO_PSEL(DT_NODELABEL(button_fnc), gpios);

	if (resetreas != NRF_POWER_RESETREAS_VBUS_MASK) {
		return;
	}
	k_busy_wait(20000); /* let a bouncing plug settle */
	if (nrf_power_usbregstatus_vbusdet_get(NRF_POWER)) {
		return; /* a real plug-in */
	}
	nrf_gpio_pin_set(rail);
	nrf_gpio_cfg_output(rail);
	nrf_gpio_cfg_sense_input(fn, NRF_GPIO_PIN_PULLUP, NRF_GPIO_PIN_SENSE_LOW);
	nrf_power_resetreas_clear(NRF_POWER, UINT32_MAX);
	nrf_power_system_off(NRF_POWER);
	CODE_UNREACHABLE;
}
