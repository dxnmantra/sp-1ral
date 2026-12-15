/*
 * sp-1ral SDK: bit-bang eMMC driver (CONFIG_SPRL_EMMC). 1-bit bus, 512-byte blocks,
 * single-block CMD17 read / CMD24 write. Used by the launcher (read) and the installer
 * (read + write). Apps must never write the image library (CONTRACTS §4).
 *
 * Every wait is wall-clock bounded and feeds the WDT (D-014). Not thread-safe: one caller.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_EMMC_H_
#define SPRL_EMMC_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPRL_EMMC_BLOCK 512u

/* Worst case of sprl_emmc_write per block, all tries and the CMD13 recovery included
 * (D-019). A bound, not a spec number. Host timeouts derive from it (CONTRACTS §6).
 */
#define SPRL_EMMC_WRITE_BLOCK_MAX_MS 1500u
/* Worst case of sprl_emmc_read per block: 3 tries x (10 ms response + 250 ms data start). */
#define SPRL_EMMC_READ_BLOCK_MAX_MS 800u

/* Power up + identify + select the card. 0 or -errno. *blocks = EXT_CSD SEC_COUNT. */
int sprl_emmc_init(uint32_t *blocks);
/* Read n blocks starting at block lba. Every block CRC16-checked, 3 tries. 0 or -errno. */
int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n);

/* Write path: only with CONFIG_SPRL_EMMC_WRITE (default n, D-020). Without it these
 * are not built, so a call is a link error.
 *
 * sprl_emmc_set_write_window: the only blocks sprl_emmc_write will ever touch,
 * [first_lba, first_lba + count). Set once (a second call is -EALREADY); no window set =
 * every write refused. Defence in depth behind the caller's own guard.
 */
int sprl_emmc_set_write_window(uint32_t first_lba, uint32_t count);
/* Write n blocks starting at block lba (CMD24 each): CRC16 sent, CRC status token
 * checked, busy + CMD13 waited. -EPERM (nothing written) if any block is outside the
 * write window. 0 or -errno.
 */
int sprl_emmc_write(uint32_t lba, const uint8_t *buf, uint32_t n);

/* The window check (pure, host-tested): n >= 1 blocks at lba all inside
 * [first, first + count), with no 32-bit wrap anywhere.
 */
static inline bool sprl_emmc_window_ok(uint32_t first, uint32_t count, uint32_t lba,
				       uint32_t n)
{
	return count != 0 && n != 0 && first + count > first && lba >= first &&
	       lba - first < count && n <= count - (lba - first);
}

/* eMMC supply off, reset asserted. */
void sprl_emmc_off(void);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_EMMC_H_ */
