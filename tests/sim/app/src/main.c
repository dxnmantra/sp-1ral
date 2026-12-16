/*
 * sp1-sim test app (tests/sim/test_sim.py). Mode from -testargs:
 *   oops  k_oops() -> the sim must exit 13 (FAULT)
 *   emmc  eMMC window checks as the installer sets it (CONTRACTS §4/§6):
 *         all pass -> sprl_exit() (exit 10), any fails -> k_oops() (exit 13)
 *   rr=X  sprl_reset_reason() == X (hex) -> exit 10, else k_oops() -> 13
 *   hang=T the main loop (the only WDT feeder, SPRL_WDT_TIMER_FEED=n) stops at T
 *   none  feeds forever; the bridge reports every decoded key (transport ladder enabled here)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <cmdline.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>

#define LIB_START 7602176u                 /* SEC_COUNT 7,733,248 - 64 MiB */
#define WIN_FIRST LIB_START                /* slot 0: lib_start */
#define WIN_COUNT (64u * 2048u)            /* 64 slots of 1 MiB, to the card's end */

/* -testargs word: argument matching `a` (exact, or "a=..." when a ends in '='), or NULL */
static const char *arg(const char *a)
{
	int argc;
	char **argv;
	size_t n = strlen(a);

	native_get_test_cmd_line_args(&argc, &argv);
	for (int i = 0; i < argc; i++) {
		if (a[n - 1] == '=' ? !strncmp(argv[i], a, n) : !strcmp(argv[i], a)) {
			return argv[i] + (a[n - 1] == '=' ? n : 0);
		}
	}
	return NULL;
}

static bool emmc_checks(void)
{
	static uint8_t b[2 * SPRL_EMMC_BLOCK];
	uint32_t blocks = 0;

	memset(b, 0xA5, sizeof(b));
	bool ok = sprl_emmc_init(&blocks) == 0 && blocks == 7733248u &&
		  sprl_emmc_write(WIN_FIRST, b, 1) == -EPERM && /* no window yet */
		  sprl_emmc_set_write_window(WIN_FIRST, WIN_COUNT) == 0 &&
		  sprl_emmc_set_write_window(0, 1) == -EALREADY &&
		  sprl_emmc_write(WIN_FIRST, b, 1) == 0 &&
		  sprl_emmc_write(WIN_FIRST - 1, b, 1) == -EPERM &&
		  sprl_emmc_write(WIN_FIRST + WIN_COUNT - 1, b, 2) == -EPERM &&
		  sprl_emmc_write(0, b, 1) == -EPERM;

	memset(b, 0, sizeof(b));
	return ok && sprl_emmc_read(WIN_FIRST, b, 1) == 0 && b[0] == 0xA5 &&
	       b[SPRL_EMMC_BLOCK - 1] == 0xA5;
}

int main(void)
{
	const char *rr = arg("rr=");

	if (rr) {
		if (sprl_reset_reason() != strtoul(rr, NULL, 16)) {
			k_oops();
		}
		sprl_exit();
	}
	if (arg("oops")) {
		k_oops();
	}
	if (arg("emmc")) {
		if (!emmc_checks()) {
			k_oops();
		}
		sprl_exit();
	}

	/* Thread-fed like apps/engine: feed every 1 s; hang=T stops feeding at sim time T. */
	const char *hang = arg("hang=");
	int64_t stop = hang ? strtoll(hang, NULL, 10) : INT64_MAX;

	while (k_uptime_get() < stop) {
		sprl_wdt_feed();
		k_msleep(1000);
	}
	k_sleep(K_FOREVER);
	return 0;
}
