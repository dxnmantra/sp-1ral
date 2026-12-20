/*
 * sp-1ral launcher v0. Lives at 0x20000, never erases
 * itself.
 *
 * Boot = two passes through the TE bootloader:
 *   1. Normal Zephyr boot into main(): read the requests (GPREGRET2, RAM block), the
 *      menu combo and the app slot, decide (core.c lk_decide), install, show the menu
 *      or go back to SYSTEM_OFF (USB-only wake). To boot the app: write the RAM handoff
 *      block (best effort), set GPREGRET2 = SPRL_GPREGRET2_LAUNCH, soft reset.
 *   2. fastpath.S sees LAUNCH + RESETREAS.SREQ and jumps to 0x30000 before Zephyr
 *      touches any peripheral (or writes REFUSED and lets this main open the menu).
 * Cost: one extra pass through the TE bootloader per app boot.
 *
 * WDT: the kit's timer feeds it only while the system workqueue/input heartbeat and this
 * thread's channel (sprl_wdt_feed(), CONFIG_SPRL_WDT_APP_FEED) are alive. This thread feeds
 * from the menu loop, every eMMC command, every flash page. A hang here resets the device.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>
#include <sprl/status.h>
#include "core.h"

/* fastpath.S uses literals; keep them equal to the ABI and the MDK. */
BUILD_ASSERT(SPRL_GPREGRET2_LAUNCH == 0x5B && SPRL_GPREGRET2_REFUSED == 0x5C &&
	     SPRL_APP_ADDR == 0x30000 && SPRL_APP_SIZE == 0xCD000 &&
	     SPRL_HANDOFF_ADDR == 0x2003FF00);
BUILD_ASSERT(NRF_POWER_BASE == 0x40000000 && offsetof(NRF_POWER_Type, RESETREAS) == 0x400 &&
	     offsetof(NRF_POWER_Type, GPREGRET2) == 0x520);
/* core.h RESETREAS bits = the MDK's */
BUILD_ASSERT(POWER_RESETREAS_RESETPIN_Msk == LK_RR_RESETPIN &&
	     POWER_RESETREAS_DOG_Msk == LK_RR_DOG && POWER_RESETREAS_SREQ_Msk == LK_RR_SREQ &&
	     POWER_RESETREAS_LOCKUP_Msk == LK_RR_LOCKUP && POWER_RESETREAS_OFF_Msk == LK_RR_OFF &&
	     POWER_RESETREAS_DIF_Msk == LK_RR_DIF && POWER_RESETREAS_VBUS_Msk == LK_RR_VBUS);
/* The launcher code sits at 0x20000 and ends below its lstate page (0x2F000, the last
 * page of the 64 KB launcher region): the linker refuses code that would grow into it.
 */
BUILD_ASSERT(DT_REG_ADDR(DT_CHOSEN(zephyr_code_partition)) == SPRL_LAUNCHER_ADDR);
BUILD_ASSERT(DT_REG_ADDR(DT_CHOSEN(zephyr_code_partition)) +
		     DT_REG_SIZE(DT_CHOSEN(zephyr_code_partition)) <= LK_LSTATE_ADDR);
BUILD_ASSERT(CONFIG_FLASH_LOAD_OFFSET + CONFIG_FLASH_LOAD_SIZE <= LK_LSTATE_ADDR);
BUILD_ASSERT(DT_REG_ADDR(DT_NODELABEL(lstate_partition)) == LK_LSTATE_ADDR &&
	     DT_REG_SIZE(DT_NODELABEL(lstate_partition)) == LK_PAGE);
/* The launcher owns power-off and has no exit gesture (sdk Kconfig). */
BUILD_ASSERT(!IS_ENABLED(CONFIG_SPRL_POWER_KEY) &&
	     !IS_ENABLED(CONFIG_SPRL_EXIT_GESTURE) &&
	     IS_ENABLED(CONFIG_SPRL_WDT_APP_FEED));

#define LSTATE        ((const struct sprl_lstate *)LK_LSTATE_ADDR)
#define APP           ((const uint8_t *)SPRL_APP_ADDR)
/* No source gives a BTN_COM settle time or an adc-keys latency at boot.
 * 150 ms = settle + a few 20 ms
 * adc-keys samples. Tune on hardware.
 */
#define COMBO_WAIT_MS 150
/* Play is the top of the Track ladder (board dts, measured: all four Tracks 1547 mV, Play
 * 1600 mV); adc-keys decodes it as INPUT_KEY_PLAY. Both opening the menu is harmless.
 */
#define IDLE_MS       60000
#define CONFIRM_MS    1000 /* Function released before this = confirm (3 s = power-off) */
/* Before any reset: wait this long for the ladder keys to be up (the TE bootloader
 * enters DFU on Track1+4 held at reset, research S2), then reset anyway.
 */
#define RELEASE_MS    10000
#define CHARGE_BLIP_MS 300
/* Page indicator, 8 pages: page p's LED = the LED of in-page slot p (pages 1-4 = Track1-4
 * left to right, 5-8 = Play1-4 top to bottom).
 * - Flash: on menu entry and after each rocker FF/RW, for PAGE_FLASH_MS only the page LED
 *   is lit, at full brightness, nothing blinks.
 * - Breath: in the slot view the page LED fades slowly from its slot level (off or 1/8)
 *   to full and back (core.c lk_breath, LK_BREATH_MS).
 * - Steady 1/8 = valid slot, fast full-brightness blink = cursor, slow fade = page. Cursor on
 *   the page LED: it blinks, and its bright phase follows the fade (1/8..full), so both show.
 */
#define PAGE_FLASH_MS 400
#define BLINK_MS      250 /* cursor on/off */
#define FRAME_MS      25  /* menu LED update + WDT feed period, smooth enough for the fade */
#define ERR_SHOW_MS   3000 /* a failed install shows its error code this long, then the menu */

static const struct device *const flash = DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));
static const struct gpio_dt_spec fn_btn = GPIO_DT_SPEC_GET(DT_NODELABEL(button_fnc), gpios);
/* slots 0-3 = Track1-4 LEDs, 4-7 = Play1-4 LEDs, by sp1.dts label only (no pins here):
 * led_play_1 is the top Play LED (P1.13) ... led_play_4 the bottom (P0.01), the same order
 * as the app icon bits (CONTRACTS §3), so in-page slots 4-7 and pages 5-8 count top down.
 */
static const struct pwm_dt_spec leds[8] = {
	PWM_DT_SPEC_GET(DT_NODELABEL(led_track_1)), PWM_DT_SPEC_GET(DT_NODELABEL(led_track_2)),
	PWM_DT_SPEC_GET(DT_NODELABEL(led_track_3)), PWM_DT_SPEC_GET(DT_NODELABEL(led_track_4)),
	PWM_DT_SPEC_GET(DT_NODELABEL(led_play_1)),  PWM_DT_SPEC_GET(DT_NODELABEL(led_play_2)),
	PWM_DT_SPEC_GET(DT_NODELABEL(led_play_3)),  PWM_DT_SPEC_GET(DT_NODELABEL(led_play_4)),
};

static uint32_t boot_reason;
static uint32_t emmc_blocks;
static uint8_t buf[LK_IO_BUF];
static struct sprl_image_header hdr; /* static: off the main stack */

/* ---- input ---- */

struct key {
	uint16_t code;
	int32_t value;
};
K_MSGQ_DEFINE(keys, sizeof(struct key), 8, 4);
static atomic_t held; /* bit0-3 Track1-4 down, bit4 Play down */

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY) {
		return;
	}
	if (evt->code >= INPUT_KEY_1 && evt->code <= INPUT_KEY_4) {
		evt->value ? atomic_set_bit(&held, evt->code - INPUT_KEY_1)
			   : atomic_clear_bit(&held, evt->code - INPUT_KEY_1);
	} else if (evt->code == INPUT_KEY_PLAY) {
		evt->value ? atomic_set_bit(&held, 4) : atomic_clear_bit(&held, 4);
	}
	struct key k = {evt->code, evt->value};

	(void)k_msgq_put(&keys, &k, K_NO_WAIT);
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);

/* ---- flash + eMMC for lk_install(), guarded ---- */

/* Every erase/write goes through these two. lk_flash_range_ok() refuses anything
 * outside the app slot (0x30000-0xFD000) and the lstate page (0x2F000): the TE
 * bootloader, the launcher code, app settings, 0xFE000 and the reserved page 0xFF000
 * are unreachable.
 */
static int io_erase(uint32_t addr)
{
	if (!lk_flash_range_ok(addr, LK_PAGE) || addr % LK_PAGE) {
		return -EPERM;
	}
	sprl_wdt_feed(); /* a page erase stalls the CPU ~85 ms */
	int err = flash_erase(flash, addr, LK_PAGE);

	sprl_wdt_feed();
	return err;
}

static int io_write(uint32_t addr, const void *data, uint32_t len)
{
	if (!lk_flash_range_ok(addr, len)) {
		return -EPERM;
	}
	return flash_write(flash, addr, data, len);
}

static const uint8_t *io_map(uint32_t addr)
{
	return (const uint8_t *)(uintptr_t)addr;
}

/* ---- status patterns (CONTRACTS §13, sprl/status.h) ---- */

static void leds_status(int state, uint32_t arg, uint32_t t)
{
	uint8_t lvl[8];

	(void)sprl_status_frame(state, arg, t, lvl);
	for (uint32_t i = 0; i < 8; i++) {
		(void)pwm_set_pulse_dt(&leds[i],
				       (uint32_t)((uint64_t)leds[i].period * lvl[i] / SPRL_ST_FULL));
	}
}

/* lk_install calls this per page (3 passes); the blink runs on uptime. */
static void on_progress(uint32_t done, uint32_t total)
{
	leds_status(SPRL_ST_PROGRESS, done * 100u / total, k_uptime_get_32());
}

/* No console in the launcher: the code is on the LEDs only. WDT fed. */
static void show_error(uint32_t code)
{
	int64_t t0 = k_uptime_get();

	for (int64_t t = 0; t < ERR_SHOW_MS; t = k_uptime_get() - t0) {
		sprl_wdt_feed();
		leds_status(SPRL_ST_ERROR, code, (uint32_t)t);
		k_msleep(FRAME_MS);
	}
}

static const struct lk_io io = {
	.map = io_map,
	.erase = io_erase,
	.write = io_write,
	.read = sprl_emmc_read, /* read only: the launcher never calls sprl_emmc_write */
	.feed = sprl_wdt_feed,
	.progress = on_progress,
};

/* ---- eMMC library (CONTRACTS §4) ---- */

static int lib_ready(void)
{
	static int err = 1; /* 1 = not tried yet; one init attempt per boot */

	if (err == 1) {
		err = sprl_emmc_init(&emmc_blocks);
		if (!err && emmc_blocks <= 2 * LK_LIB_BLOCKS) {
			err = -ENOSPC;
		}
	}
	return err;
}

static uint32_t slot_lba(uint32_t slot)
{
	return emmc_blocks - LK_LIB_BLOCKS + slot * LK_SLOT_BLOCKS;
}

static bool slot_valid(uint32_t slot)
{
	if (lib_ready() || sprl_emmc_read(slot_lba(slot), buf, 1)) {
		return false;
	}
	memcpy(&hdr, buf, sizeof(hdr));
	return lk_header_ok(&hdr);
}

/* 0 = installed and verified; else the error code, already shown for ERR_SHOW_MS. */
static uint32_t install(uint32_t slot)
{
	uint32_t code;

	leds_status(SPRL_ST_PROGRESS, 0, 0); /* t = 0: Track1 lit while the card starts */
	if (lib_ready()) {
		code = SPRL_ERR_NOCARD;
	} else {
		int err = lk_install(&io, slot, slot_lba(slot), buf);

		code = err ? lk_err_code(err) : 0;
	}
	if (code) {
		show_error(code);
	}
	return code;
}

/* ---- leave ---- */

/* Never reset with ladder keys held: bounded wait, WDT fed. */
static void wait_keys_up(void)
{
	int64_t end = k_uptime_get() + RELEASE_MS;

	while (atomic_get(&held) && k_uptime_get() < end) {
		sprl_wdt_feed();
		k_msleep(20);
	}
}

static FUNC_NORETURN void launch(void)
{
	struct sprl_handoff h;

	wait_keys_up();
	sprl_emmc_off(); /* don't hand the app a powered card on driven pins */

	(void)sprl_handoff_read(&h);
	h.request = SPRL_REQ_NONE;
	h.request_arg = 0;
	h.image_slot = lk_lstate_ok(LSTATE) ? LSTATE->selected_slot : SPRL_SLOT_UNKNOWN;
	h.boot_reason = boot_reason;
	h.volume_off = 0;
	h.volume_len = 0;
	h.boot_count++;
	sprl_handoff_write(&h); /* best effort: the TE bootloader may scrub RAM */

	sprl_gpregret2_set(SPRL_GPREGRET2_LAUNCH);
	nrf_power_resetreas_clear(NRF_POWER, UINT32_MAX); /* next boot sees SREQ only */
	sys_reboot(SYS_REBOOT_COLD);
}

/* sprl_poweroff(): codecs, BT, LEDs, eMMC (supply off + reset), button rail, osc,
 * Function release (bounded), wake = Function level; VBUS rising wakes by hardware.
 */
static FUNC_NORETURN void power_off(void)
{
	sprl_poweroff();
}

/* Woken from SYSTEM_OFF by USB plug-in alone. One short Play1 blip ("USB seen,
 * not booting"), then SYSTEM_OFF again. The BQ24232 charges on its own. Function wakes
 * the device normally.
 */
static FUNC_NORETURN void charge_standby(void)
{
	(void)pwm_set_pulse_dt(&leds[4], leds[4].period / 8);
	k_msleep(CHARGE_BLIP_MS);
	power_off();
}

/* ---- menu ---- */

static void leds_show(uint8_t on_mask, uint32_t sel, bool blink_on)
{
	for (uint32_t i = 0; i < 8; i++) {
		bool on = (i == sel) ? blink_on : (on_mask & BIT(i));

		(void)pwm_set_pulse_dt(&leds[i], on ? leds[i].period / 8 : 0);
	}
}

static void leds_page(uint32_t page) /* page LED only, full brightness */
{
	for (uint32_t i = 0; i < 8; i++) {
		(void)pwm_set_pulse_dt(&leds[i], i == page ? leds[i].period : 0);
	}
}

/* Slot view: valid = steady 1/8, cursor sel blinks at full, page LED breathes (both: a fading blink). */
static void leds_menu(uint8_t on_mask, uint32_t sel, uint32_t page, uint32_t ms)
{
	for (uint32_t i = 0; i < 8; i++) {
		uint32_t dim = leds[i].period / 8, lvl = (on_mask & BIT(i)) ? dim : 0;

		bool blink_on = (ms / BLINK_MS) % 2 == 0;

		if (i == sel && i == page) {
			/* both: the blink's bright phase follows the page fade (dim..full) */
			lvl = blink_on ? lk_breath(ms, dim, leds[i].period) : 0;
		} else if (i == sel) {
			lvl = blink_on ? leds[i].period : 0; /* the cursor: full-brightness blink */
		} else if (i == page) {
			lvl = lk_breath(ms, lvl, leds[i].period);
		}
		(void)pwm_set_pulse_dt(&leds[i], lvl);
	}
}

/* safe = entered after a crash or a refused launch: the idle timeout powers off
 * instead of relaunching the same app.
 */
static FUNC_NORETURN void menu(bool app_ok, bool safe)
{
	uint64_t valid = 0; /* bit i = library slot i has a good header */
	/* All 64 slots, 8 per page (8 pages); rocker FF/RW pages (core.c lk_menu_key). */
	uint32_t sel = lk_menu_start(LSTATE);
	int64_t last, fn_down = -1, page_until;
	struct key k;

	leds_show(0xFF, 0xFF, false); /* all on = reading the library */
	for (uint32_t i = 0; i < LK_SLOTS; i++) {
		if (slot_valid(i)) {
			valid |= BIT64(i);
		}
		sprl_wdt_feed();
	}

	last = k_uptime_get();
	page_until = last + PAGE_FLASH_MS; /* show the starting page */
	for (;;) {
		uint32_t page = sel / LK_PAGE_SLOTS;
		int64_t now = k_uptime_get();

		sprl_wdt_feed();
		if (now < page_until) {
			leds_page(page);
		} else {
			leds_menu((uint8_t)(valid >> (page * LK_PAGE_SLOTS)), sel % LK_PAGE_SLOTS,
				  page, (uint32_t)now);
		}
		if (k_msgq_get(&keys, &k, K_MSEC(FRAME_MS)) == 0) {
			last = k_uptime_get();
			if (k.code == INPUT_KEY_POWER && k.value && atomic_test_bit(&held, 4)) {
				/* Play held through the 3 s Function press = boot the
				 * app slot as-is (stale lstate after a bundle flash). Only with
				 * a valid app tag; refused -> stay in the menu.
				 */
				if (lk_adopt(&io) == 0) {
					launch();
				}
				app_ok = lk_app_ok(LSTATE, APP, sprl_wdt_feed);
				fn_down = -1;
			} else if (k.code == INPUT_KEY_POWER && k.value) {
				power_off(); /* 3 s Function; never during an install */
			} else if (k.value && k.code >= INPUT_KEY_1 && k.code <= INPUT_KEY_4) {
				sel = lk_menu_key(sel, LK_MK_TRACK1 + (k.code - INPUT_KEY_1));
			} else if (k.value && k.code == INPUT_KEY_PLAY) {
				sel = lk_menu_key(sel, LK_MK_PLAY); /* Track row <-> Play row */
			} else if (k.value && (k.code == INPUT_KEY_FASTFORWARD ||
						k.code == INPUT_KEY_BACK)) {
				/* rocker FF/RW (sp1.dts adc_keys_transport, enabled by the
				 * launcher overlay): next/previous page, wraps
				 */
				sel = lk_menu_key(sel, k.code == INPUT_KEY_FASTFORWARD ? LK_MK_NEXT
										       : LK_MK_PREV);
				page_until = k_uptime_get() + PAGE_FLASH_MS;
			} else if (k.code == INPUT_KEY_MENU && k.value) {
				fn_down = k_uptime_get();
			} else if (k.code == INPUT_KEY_MENU && fn_down >= 0) {
				/* release of a press seen in the menu (not the power-on press) */
				if (k_uptime_get() - fn_down < CONFIRM_MS && (valid & BIT64(sel))) {
					/* progress bar while copying, error code if it fails */
					if (install(sel) == 0) {
						launch();
					}
					valid &= ~BIT64(sel); /* failed: show it as not bootable */
					app_ok = lk_app_ok(LSTATE, APP, sprl_wdt_feed);
					k_msgq_purge(&keys); /* drop presses made while copying */
					last = k_uptime_get();
				}
				fn_down = -1;
			}
		}
		if (k_uptime_get() - last > IDLE_MS) {
			if (app_ok && !safe) {
				launch();
			}
			power_off();
		}
	}
}

int main(void)
{
	/* The safety kit clears RESETREAS in PRE_KERNEL_1; take its copy. */
	boot_reason = sprl_reset_reason() | nrf_power_resetreas_get(NRF_POWER);

	struct sprl_handoff ram;
	struct lk_inputs in = {
		.resetreas = boot_reason,
		.gpregret2 = sprl_gpregret2_get(),
	};
	uint32_t slot = 0;

	boot_reason = lk_boot_reason(&in); /* lk_decide() keeps reading in.resetreas */
	sprl_wdt_feed();
	/* Consume our codes; other firmwares' codes are left for them. */
	if (lk_gpregret2_ours(in.gpregret2)) {
		sprl_gpregret2_set(SPRL_GPREGRET2_NONE);
	}
	in.ram_valid = sprl_handoff_read(&ram);
	in.ram_request = ram.request;
	in.ram_arg = ram.request_arg;

	/* Function + Play held at power-on. BTN_COM (P1.10) is driven high by the
	 * btn_com_reg fixed regulator (regulator-boot-on, CONFIG_REGULATOR_FIXED).
	 */
	k_msleep(COMBO_WAIT_MS);
	in.menu_combo = gpio_pin_get_dt(&fn_btn) > 0 && atomic_test_bit(&held, 4);
	in.app_ok = lk_app_ok(LSTATE, APP, sprl_wdt_feed);

	enum lk_action act = lk_decide(&in, &slot);

	switch (act) {
	case LK_CHARGE:
		charge_standby();
	case LK_BOOT_APP:
		launch();
	case LK_INSTALL_SLOT:
		if (install(slot) == 0) {
			launch();
		}
		in.app_ok = lk_app_ok(LSTATE, APP, sprl_wdt_feed);
		break;
	case LK_MENU:
	case LK_MENU_SAFE:
		break;
	}
	k_msgq_purge(&keys);
	menu(in.app_ok, act == LK_MENU_SAFE);
	return 0;
}
