/*
 * eMMC write windows (sprl/emmc.h), shared by the driver (emmc.c) and the sim (emmc_sim.c).
 * Pure C: host-tested in sdk/lib/sprl/tests/test_emmc_win.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <sprl/emmc.h>
#include "emmc_win.h"

static struct sprl_emmc_window win[SPRL_EMMC_WINDOWS];
static uint32_t nwin; /* 0 = no window = every write refused */

int sprl_emmc_set_write_windows(const struct sprl_emmc_window *w, uint32_t n)
{
	if (nwin) {
		return -EALREADY;
	}
	if (n == 0 || n > SPRL_EMMC_WINDOWS) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (!sprl_emmc_window_ok(w[i].first, w[i].count, w[i].first, w[i].count)) {
			return -EINVAL;
		}
		for (uint32_t j = 0; j < i; j++) { /* disjoint: no block of one in the other */
			if (w[i].first < w[j].first + w[j].count &&
			    w[j].first < w[i].first + w[i].count) {
				return -EINVAL;
			}
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		win[i] = w[i];
	}
	nwin = n;
	return 0;
}

bool z_sprl_emmc_write_allowed(uint32_t lba, uint32_t n)
{
	return sprl_emmc_windows_ok(win, nwin, lba, n);
}
