/*
 * sp-1ral SDK hardware layer, sp1-sim (native_sim). Command-line options, RESETREAS,
 * GPREGRET2 + handoff block (handoff.bin), the TE bootloader's WDT, and exits
 * (docs/CONTRACTS.md §7).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <cmdline.h>
#include <nsi_host_trampolines.h>
#include <posix_board_if.h>
#include <posix_native_task.h>
#include <sprl/sim.h>
#include "../hw.h"
#include "sprl_sim_bottom.h"

/* TE bootloader WDT ~5 s [guide: wiki.html § Compiling for the bootloader,
 * as in safety.c]
 */
#define SIM_WDT_MS 5000

BUILD_ASSERT(sizeof(struct sprl_handoff) <= SPRL_SIM_HANDOFF_LEN - 1);

/* Options as strings: the native_sim parser zeroes every dest before parsing
 * (nsi_cmdline_common.c nsi_cmd_args_set_defaults), so defaults are applied after.
 */
static char *dir, *resetreas_opt, *wdt_opt, *stop_opt, *audio_opt;
static bool wait_client;

static uint32_t resetreas;
static bool wdt_on;
static int64_t stop_feed_at;

static struct sprl_handoff ram;
static uint8_t gpregret2;
static bool loaded;   /* handoff.bin read: only then is it written back at exit */
static bool keep_ram; /* soft reset (exit 10/13): the RAM block survives */

static void add_options(void)
{
	static struct args_struct_t opts[] = {
		{.option = "sprl-dir", .name = "path", .type = 's', .dest = &dir,
		 .descript = "sim dir: handoff.bin, emmc.img, bridge.sock "
			     "(default $SPRL_SIM_DIR, else ./sprl-sim)"},
		{.option = "sprl-resetreas", .name = "hex", .type = 's', .dest = &resetreas_opt,
		 .descript = "RESETREAS seen at boot, hex (default 0x4, SREQ)"},
		{.option = "sprl-wdt", .name = "on|off", .type = 's', .dest = &wdt_opt,
		 .descript = "the bootloader's 5 s watchdog runs (default on)"},
		{.option = "sprl-stop-feed-at", .name = "ms", .type = 's', .dest = &stop_opt,
		 .descript = "test hook: ignore watchdog feeds after this sim time"},
		{.option = "sprl-audio", .name = "wav", .type = 's', .dest = &audio_opt,
		 .descript = "write the app's sprl_sim_audio() output to <sim dir>/audio.wav"},
		{.is_switch = true, .option = "sprl-wait", .type = 'b', .dest = &wait_client,
		 .descript = "boot only once a bridge client has connected and sent a line"},
		ARG_TABLE_ENDMARKER};

	native_add_command_line_opts(opts);
}
NATIVE_TASK(add_options, PRE_BOOT_1, 20);

/* Non-empty, whole string, no overflow, 0..max; else exit with an error. */
static long long num_opt(const char *name, const char *s, int base, long long max)
{
	char *end;
	long long v;

	errno = 0;
	v = s && *s ? strtoll(s, &end, base) : -1;
	if (v < 0 || v > max || errno || *end) {
		posix_print_error_and_exit("sprl-sim: --%s=%s: want a number 0..%lld\n", name,
					   s ? s : "", max);
	}
	return v;
}

static void sim_open(void)
{
	resetreas = resetreas_opt ? num_opt("sprl-resetreas", resetreas_opt, 16, UINT32_MAX)
				  : 0x4; /* SREQ */
	stop_feed_at = stop_opt ? num_opt("sprl-stop-feed-at", stop_opt, 10, INT64_MAX - 1)
				: INT64_MAX;
	if (wdt_opt && strcmp(wdt_opt, "on") && strcmp(wdt_opt, "off")) {
		posix_print_error_and_exit("sprl-sim: --sprl-wdt=%s: want on or off\n", wdt_opt);
	}
	wdt_on = !wdt_opt || !strcmp(wdt_opt, "on");
	if (audio_opt && strcmp(audio_opt, "wav")) {
		posix_print_error_and_exit("sprl-sim: --sprl-audio=%s: want wav\n", audio_opt);
	}
	if (!dir) {
		dir = nsi_host_getenv("SPRL_SIM_DIR");
	}
	sprl_sim_bottom_open(dir && *dir ? dir : "./sprl-sim", wait_client);
	if (audio_opt) {
		sprl_sim_bottom_audio_open(dir && *dir ? dir : "./sprl-sim");
	}
	(void)sprl_sim_bottom_pio(SPRL_SIM_F_HANDOFF, 0, &ram, sizeof(ram), 0);
	(void)sprl_sim_bottom_pio(SPRL_SIM_F_HANDOFF, SPRL_SIM_HANDOFF_LEN - 1, &gpregret2, 1,
				  0);
	loaded = true;
}
NATIVE_TASK(sim_open, PRE_BOOT_2, 20);

/* GPREGRET2 carries over everything but a WDT reset (sim_exit()). The RAM block carries over only a
 * soft reset (sprl_exit, fault reboot); power-off, WDT and a clean exit clear it
 * (CONTRACTS §2b: best effort; §7).
 */
static void sim_save(void)
{
	static const uint8_t zero[SPRL_SIM_HANDOFF_LEN - 1];

	if (!loaded) {
		return;
	}
	(void)sprl_sim_bottom_pio(SPRL_SIM_F_HANDOFF, 0, keep_ram ? (void *)&ram : (void *)zero,
				  keep_ram ? sizeof(ram) : sizeof(zero), 1);
	(void)sprl_sim_bottom_pio(SPRL_SIM_F_HANDOFF, SPRL_SIM_HANDOFF_LEN - 1, &gpregret2, 1,
				  1);
}
NATIVE_TASK(sim_save, ON_EXIT, 20);

static void sim_line(const char *fmt, int v)
{
	char l[48];
	int n = snprintk(l, sizeof(l), "{\"t\":%lld,", (long long)k_uptime_get());

	n += snprintk(l + n, sizeof(l) - n, fmt, v);
	sprl_sim_bottom_send(l, n);
}

static FUNC_NORETURN void sim_exit(int code)
{
	keep_ram = code == Z_SPRL_HW_EXIT || code == Z_SPRL_HW_FAULT;
	if (code == Z_SPRL_HW_WDT) {
		gpregret2 = 0; /* hardware loses GPREGRET2 on a DOG reset (seen on a real unit) */
	}
	sim_line("\"exit\":%d}\n", code);
	posix_exit(code);
}

uint32_t z_sprl_hw_resetreas_take(void)
{
	uint32_t r = resetreas;

	resetreas = 0;
	return r;
}

static void wdt_expired(struct k_timer *t)
{
	ARG_UNUSED(t);
	z_sprl_hw_reboot(Z_SPRL_HW_WDT);
}
static K_TIMER_DEFINE(sim_wdt, wdt_expired, NULL);

/* Feeds before the kernel runs are dropped: the WDT timer starts at POST_KERNEL.
 * --sprl-stop-feed-at=T: feeds after T are ignored, as if the firmware stopped feeding.
 */
void z_sprl_hw_wdt_feed(void)
{
	if (!k_is_pre_kernel() && wdt_on && k_uptime_get() <= stop_feed_at) {
		k_timer_start(&sim_wdt, K_MSEC(SIM_WDT_MS), K_NO_WAIT);
		sim_line("\"wdt\":%d}\n", 1);
	}
}

static int wdt_init(void)
{
	z_sprl_hw_wdt_feed();
	return 0;
}
SYS_INIT(wdt_init, POST_KERNEL, 0);

/* The bridge drives Function on gpio-emul (active low). */
bool z_sprl_hw_fn_down(void)
{
	static const struct gpio_dt_spec fn = GPIO_DT_SPEC_GET(DT_NODELABEL(button_fnc), gpios);

	return gpio_pin_get_raw(fn.port, fn.pin) == 0;
}

uint8_t z_sprl_hw_gpregret2_get(void)
{
	return gpregret2;
}

void z_sprl_hw_gpregret2_set(uint8_t val)
{
	gpregret2 = val;
}

volatile struct sprl_handoff *z_sprl_hw_handoff(void)
{
	return &ram;
}

void sprl_sim_audio(const int16_t *lr, uint32_t frames)
{
	sprl_sim_bottom_audio(lr, frames);
}

FUNC_NORETURN void z_sprl_hw_reboot(int why)
{
	sim_exit(why);
}

FUNC_NORETURN void z_sprl_hw_poweroff(void)
{
	sim_exit(Z_SPRL_HW_POWEROFF);
}

void z_sprl_hw_false_usb_wake(void)
{
	/* the sim has no USB power to lose */
}
