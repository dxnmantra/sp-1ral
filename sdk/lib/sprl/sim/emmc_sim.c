/*
 * sp1-sim eMMC (sprl/emmc.h) on the sim dir's emmc.img: the SP-1's capacity
 * (SEC_COUNT 7,733,248, so lib_start = 7,602,176 as on hardware) and the same write
 * windows as emmc.c (emmc_win.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <posix_board_if.h>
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

/* Read timing per bus, us, fitted to a real unit's bench (current driver, no load): a request
 * of n blocks takes req + n x blk, of which cpu_req + n x cpu_blk is CPU (charged with
 * posix_cpu_hold) and the rest the DMA wait (a busy wait: the sim's 10 ms tick can't sleep
 * 300 us; on hardware the thread sleeps). Within ~5 % at 1-8 blocks per request; bit-bang is
 * one block per command, all CPU but the card's wait.
 */
static const struct {
	uint16_t req, blk, cpu_req, cpu_blk;
} timing[] = {
	[SPRL_EMMC_BITBANG] = {0, 2100, 0, 2032},
	[SPRL_EMMC_M16] = {200, 400, 130, 120},
	[SPRL_EMMC_M32] = {130, 280, 130, 120},
};
static enum sprl_emmc_bus bus;

int sprl_emmc_init(uint32_t *blocks)
{
	bus = IS_ENABLED(CONFIG_SPRL_EMMC_SPIM) ? SPRL_EMMC_M16 : SPRL_EMMC_BITBANG; /* as emmc.c */
	*blocks = SPRL_SIM_EMMC_BLOCKS;
	return 0;
}

int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n)
{
	uint32_t t = timing[bus].req + n * timing[bus].blk;
	uint32_t cpu = timing[bus].cpu_req + n * timing[bus].cpu_blk;

	posix_cpu_hold(cpu);
	k_busy_wait(t - cpu);
	return blocks_io(lba, buf, n, 0);
}

/* The sim card's bus only sets the read timing. */
int sprl_emmc_set_bus(enum sprl_emmc_bus bus_)
{
	if (bus_ != SPRL_EMMC_BITBANG && !IS_ENABLED(CONFIG_SPRL_EMMC_SPIM)) {
		return -ENOTSUP;
	}
	bus = bus_;
	return 0;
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
	/* Write timing, an estimate from one unit's bench (the installer: ~12.7 ms a 32-block burst
	 * on SPIM 32 MHz): 2 ms a request (command + the card's busy) + 330 us a block, the
	 * CPU share as a read's.
	 */
	uint32_t t = 2000 + n * 330, cpu = 130 + n * 120;

	posix_cpu_hold(cpu);
	k_busy_wait(t - cpu);
	return blocks_io(lba, (void *)buf, n, 1);
}
#endif /* CONFIG_SPRL_EMMC_WRITE */
