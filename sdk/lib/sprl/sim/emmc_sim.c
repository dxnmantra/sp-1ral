/*
 * sp1-sim eMMC (sprl/emmc.h) on the sim dir's emmc.img: the SP-1's capacity
 * (SEC_COUNT 7,733,248, so lib_start = 7,602,176 as on hardware) and the same write
 * windows as emmc.c (emmc_win.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <zephyr/sys/util.h>
#include <sprl/emmc.h>
#include "../emmc_win.h"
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

/* The sim card has no bus: every data path reads the image the same way. */
int sprl_emmc_set_bus(enum sprl_emmc_bus bus)
{
	return bus == SPRL_EMMC_BITBANG || IS_ENABLED(CONFIG_SPRL_EMMC_SPIM) ? 0 : -ENOTSUP;
}

void sprl_emmc_stats(struct sprl_emmc_stats *s, bool clear)
{
	ARG_UNUSED(clear);
	*s = (struct sprl_emmc_stats){0};
}

void sprl_emmc_off(void)
{
}

#ifdef CONFIG_SPRL_EMMC_WRITE
int sprl_emmc_write(uint32_t lba, const uint8_t *buf, uint32_t n)
{
	if (!z_sprl_emmc_write_allowed(lba, n)) {
		return -EPERM;
	}
	return blocks_io(lba, (void *)buf, n, 1);
}
#endif /* CONFIG_SPRL_EMMC_WRITE */
