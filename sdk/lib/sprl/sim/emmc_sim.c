/*
 * sp1-sim eMMC (sprl/emmc.h) on the sim dir's emmc.img: the SP-1's capacity
 * (SEC_COUNT 7,733,248, so lib_start = 7,602,176 as on hardware) and the same write
 * window rule as emmc.c (D-020).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <sprl/emmc.h>
#include "sprl_sim_bottom.h"

static int blocks_io(uint32_t lba, void *buf, uint32_t n, int write)
{
	if (lba >= SPRL_SIM_EMMC_BLOCKS || n > SPRL_SIM_EMMC_BLOCKS - lba) {
		return -EIO;
	}
	return sprl_sim_bottom_pio(SPRL_SIM_F_EMMC, (unsigned long long)lba * SPRL_EMMC_BLOCK,
				   buf, (unsigned long)n * SPRL_EMMC_BLOCK, write)
		       ? -EIO
		       : 0;
}

int sprl_emmc_init(uint32_t *blocks)
{
	*blocks = SPRL_SIM_EMMC_BLOCKS;
	return 0;
}

int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n)
{
	return blocks_io(lba, buf, n, 0);
}

void sprl_emmc_off(void)
{
}

#ifdef CONFIG_SPRL_EMMC_WRITE
static uint32_t win_first, win_count; /* count 0 = no window = every write refused */

int sprl_emmc_set_write_window(uint32_t first_lba, uint32_t count)
{
	if (win_count) {
		return -EALREADY;
	}
	if (!sprl_emmc_window_ok(first_lba, count, first_lba, count)) {
		return -EINVAL;
	}
	win_first = first_lba;
	win_count = count;
	return 0;
}

int sprl_emmc_write(uint32_t lba, const uint8_t *buf, uint32_t n)
{
	if (!sprl_emmc_window_ok(win_first, win_count, lba, n)) {
		return -EPERM;
	}
	return blocks_io(lba, (void *)buf, n, 1);
}
#endif /* CONFIG_SPRL_EMMC_WRITE */
