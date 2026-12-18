/*
 * sp-1ral installer: writes .sprl images into the eMMC image library, .sprlmod files into
 * the mod slots below it, and sp-1ll songs + their catalog into the song region (proto 4),
 * over USB CDC ACM (1209:5370). Protocol: docs/CONTRACTS.md §6, logic in inst.c (host-tested). Host side:
 * tools/sprl_install.py. Lives in library slot 0 by convention (CONTRACTS §4).
 *
 * LEDs: Play 1 on = ready; Play 1 blinking fast = no usable eMMC (INFO still answers).
 * Gestures as usual (Function 3 s = off, Track1+4 = launcher), but run here, on the main
 * thread and only between commands: one pressed while a command runs is dropped, never
 * queued. The WDT is fed by this thread only, so a hang (a host that stops
 * reading mid-response) ends in a WDT reset, not a device stuck until unplugged.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>
#include "inst.h"

static const struct device *const uart = DEVICE_DT_GET(DT_NODELABEL(board_cdc_acm_uart));
static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(DT_ALIAS(led0)); /* Play 1 */
#define LED_SPEC(n) PWM_DT_SPEC_GET(n),
static const struct pwm_dt_spec leds[] = {DT_FOREACH_CHILD(DT_PATH(leds), LED_SPEC)};

static const struct inst_io io = {
	.read = sprl_emmc_read,
	.write = sprl_emmc_write, /* inst.c put() guard, then the driver's write window */
};
static struct inst st;
static uint8_t out[INST_OUT_MAX];

/* ---- gestures (the kit's are off in prj.conf) ---- */

#define EXIT_COMBO          (BIT(0) | BIT(3)) /* Track1 + Track4, as the kit */
#define EXIT_HOLD_MS        1200              /* = CONFIG_SPRL_EXIT_HOLD_MS default */
#define EXIT_RELEASE_MAX_MS 10000

static atomic_t busy;     /* a command is running */
static atomic_t want_off; /* Function 3 s pressed while idle */
static atomic_t tracks;   /* Track1-4 down */
static atomic_t spoiled;  /* the Track hold overlapped a command: needs a fresh press */

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY) {
		return;
	}
	if (evt->code == INPUT_KEY_POWER && evt->value && !atomic_get(&busy)) {
		atomic_set(&want_off, 1);
	}
	if (evt->code >= INPUT_KEY_1 && evt->code <= INPUT_KEY_4) {
		evt->value ? atomic_set_bit(&tracks, evt->code - INPUT_KEY_1)
			   : atomic_clear_bit(&tracks, evt->code - INPUT_KEY_1);
		if (atomic_get(&busy)) {
			atomic_set(&spoiled, 1);
		}
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);

static void ack(bool on)
{
	for (size_t i = 0; i < ARRAY_SIZE(leds); i++) {
		(void)pwm_set_pulse_dt(&leds[i], on ? leds[i].period / 2 : 0);
	}
	if (!on) {
		(void)pwm_set_pulse_dt(&led, led.period / 8);
	}
}

static int64_t combo_at = -1, armed_at = -1;

/* Called only while no command runs. Never resets with Track keys held. */
static void gestures(void)
{
	atomic_val_t t = atomic_get(&tracks);
	int64_t now = k_uptime_get();

	if (atomic_get(&want_off)) {
		sprl_emmc_off();
		sprl_poweroff();
	}
	if (armed_at >= 0) {
		if (t == 0) {
			sprl_emmc_off();
			sprl_exit();
		}
		if (now - armed_at > EXIT_RELEASE_MAX_MS) { /* not released: canceled */
			armed_at = -1;
			atomic_set(&spoiled, 1);
			ack(false);
		}
		return;
	}
	if (t != EXIT_COMBO) {
		combo_at = -1;
		atomic_set(&spoiled, 0);
	} else if (!atomic_get(&spoiled)) {
		if (combo_at < 0) {
			combo_at = now;
		} else if (now - combo_at >= EXIT_HOLD_MS) {
			armed_at = now;
			ack(true);
		}
	}
}

/* A command starts: a gesture in progress is dropped, a press before it acts first. */
static void begin_command(void)
{
	atomic_set(&busy, 1);
	if (atomic_get(&want_off)) {
		gestures(); /* powers off */
	}
	if (combo_at >= 0 || armed_at >= 0) {
		combo_at = armed_at = -1;
		atomic_set(&spoiled, 1);
		ack(false);
	}
}

/* BOOT: the launcher installs slot n at its next soft reset (CONTRACTS §2a). */
static FUNC_NORETURN void boot_slot(uint8_t code)
{
	struct sprl_handoff h;

	sprl_emmc_off();
	(void)sprl_handoff_read(&h); /* RAM block too, best effort */
	h.request = SPRL_REQ_BOOT_SLOT;
	h.request_arg = (uint32_t)sprl_gpregret2_slot(code); /* inst.c only sets valid codes */
	sprl_handoff_write(&h);
	sprl_gpregret2_set(code);
	nrf_power_resetreas_clear(NRF_POWER, UINT32_MAX); /* the launcher needs SREQ only */
	sys_reboot(SYS_REBOOT_COLD);
}

int main(void)
{
	uint32_t blocks = 0;
	/* Behind inst.c's guard, the driver refuses every write outside three windows
	 * (CONTRACTS §6): [mod slot 0, end of card) = the 15 mod slots + the 64 library slots
	 * (adjacent), [catalog, area - 8192) = the two catalog copies + the song data, with
	 * the reserved blocks between them, which the guard refuses, and sp-1ll's 64-block
	 * app-store window (§11).
	 */
	bool card = sprl_emmc_init(&blocks) == 0 && blocks > 2u * LK_LIB_BLOCKS &&
		    sprl_emmc_set_write_windows(
			    (const struct sprl_emmc_window[]){
				    {inst_mod_lba(blocks, 0), SPRL_MOD_SLOTS * SPRL_MOD_SLOT_BLOCKS +
								      LK_SLOTS * LK_SLOT_BLOCKS},
				    {SPRL_SONG_CAT, sprl_song_data_end(blocks) - SPRL_SONG_CAT},
				    {inst_store_lba(blocks), SPRL_STORE_BLOCKS},
			    },
			    3) == 0;
	int64_t blink = 0;
	uint8_t c;

	struct sprl_handoff h;

	inst_init(&st, &io, card ? blocks : 0);
	/* STATUS: the launcher's handoff fields (best effort, CONTRACTS §2b) and its state page,
	 * read through the flash's memory map. The installer never writes internal flash.
	 */
	st.handoff_valid = sprl_handoff_read(&h);
	st.boot_reason = h.boot_reason;
	st.image_slot = h.image_slot;
	st.lstate = (const struct sprl_lstate *)SPRL_LSTATE_ADDR;
	(void)pwm_set_pulse_dt(&led, led.period / 8);

	for (;;) {
		sprl_wdt_feed(); /* thread-fed (prj.conf): every wait below is bounded */
		gestures();
		if (uart_poll_in(uart, &c) != 0) {
			if (!st.blocks && armed_at < 0 && k_uptime_get() - blink > 100) {
				static bool on;

				on = !on;
				(void)pwm_set_pulse_dt(&led, on ? led.period / 8 : 0);
				blink = k_uptime_get();
			}
			k_msleep(1);
			continue;
		}
		if (c == 0) {
			begin_command();
		}
		size_t n = inst_rx(&st, c, out);

		atomic_set(&busy, 0);
		if (n == 0) {
			continue;
		}
		/* uart_poll_out blocks while the TX FIFO is full (hw-flow-control, overlay). A
		 * host that stops reading stops this loop, so the WDT resets the device.
		 */
		for (size_t i = 0; i < n; i++) {
			sprl_wdt_feed();
			uart_poll_out(uart, out[i]);
		}
		uart_poll_out(uart, 0);
		if (st.reboot || st.exit) {
			k_msleep(200); /* let the response leave before USB drops */
			if (st.exit) {
				sprl_emmc_off();
				sprl_exit();
			}
			boot_slot(st.reboot);
		}
	}
	return 0;
}
