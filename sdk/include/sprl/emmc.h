/*
 * sp-1ral SDK: eMMC driver (CONFIG_SPRL_EMMC). 1-bit bus, 512-byte blocks. Commands are
 * bit-banged; the data phase is bit-banged (CMD17 / CMD24 per block) or, with
 * CONFIG_SPRL_EMMC_SPIM, clocked by SPIM3 + EasyDMA at 16 or 32 MHz (CMD18 / CMD25 bursts).
 * Used by the launcher (read), the installer (read + write) and apps. Apps must never write
 * the image library (CONTRACTS §4).
 *
 * Every wait is wall-clock bounded and feeds the WDT. Not thread-safe: one caller. Thread
 * context only, never an ISR: long waits sleep (the SPIM3 DMA, a slow data start bit).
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

/* Worst case of sprl_emmc_write per block, all tries and the CMD13 recovery included.
 * A bound, not a spec number. Host timeouts derive from it (CONTRACTS §6).
 */
#define SPRL_EMMC_WRITE_BLOCK_MAX_MS 1500u
/* Worst case of sprl_emmc_read per block: 3 tries x (10 ms response + 250 ms data start). */
#define SPRL_EMMC_READ_BLOCK_MAX_MS 800u

/* Power up + identify + select the card. 0 or -errno. *blocks = EXT_CSD SEC_COUNT.
 * With CONFIG_SPRL_EMMC_SPIM the data bus starts at SPRL_EMMC_M16.
 */
int sprl_emmc_init(uint32_t *blocks);
/* Read n blocks starting at block lba. Every block CRC16-checked, 3 tries. 0 or -errno.
 * SPIM bus: n > 1 is one CMD23 + CMD18 burst; a failed burst is stopped (CMD12) and the
 * rest is read block by block. On any bus the last try of a block is bit-banged.
 */
int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n);

/* Data bus (CONFIG_SPRL_EMMC_SPIM): bit-bang, or SPIM3 at 16 / 32 MHz (32 MHz is over the
 * card's 26 MHz default-speed limit; every block stays CRC-checked). 0, -ENOTSUP for a
 * SPIM bus without CONFIG_SPRL_EMMC_SPIM, -ENODEV for a SPIM bus before a good init.
 */
enum sprl_emmc_bus { SPRL_EMMC_BITBANG, SPRL_EMMC_M16, SPRL_EMMC_M32 };
int sprl_emmc_set_bus(enum sprl_emmc_bus bus);

/* Counters since init (or the last clear): data CRC mismatches and timeouts (each is a
 * retry), failed bursts that were stopped and finished block by block, and tries that fell
 * back to the bit-banged data path. card_wait_cyc: hardware cycles (k_cycle_get_32) spent
 * waiting for a written card to finish (DAT0 busy and CMD13 polls).
 */
struct sprl_emmc_stats {
	uint32_t crc_errors;
	uint32_t timeouts;
	uint32_t burst_aborts;
	uint32_t fallbacks;
	uint32_t card_wait_cyc;
};
void sprl_emmc_stats(struct sprl_emmc_stats *s, bool clear);

/* Write path: only with CONFIG_SPRL_EMMC_WRITE (default n). Without it these
 * are not built, so a call is a link error.
 *
 * Write windows: the only blocks sprl_emmc_write will ever touch. Set once, up to
 * SPRL_EMMC_WINDOWS disjoint windows (a second call is -EALREADY, overlapping or empty
 * windows -EINVAL); no window set = every write refused. A write must lie wholly inside one
 * window. Defence in depth behind the caller's own guard. Three: the installer's (CONTRACTS
 * §6: mod + library slots, catalog + song data, sp-1ll's app-store window).
 */
#define SPRL_EMMC_WINDOWS 3u
struct sprl_emmc_window {
	uint32_t first, count; /* [first, first + count) */
};
int sprl_emmc_set_write_windows(const struct sprl_emmc_window *w, uint32_t n);
static inline int sprl_emmc_set_write_window(uint32_t first_lba, uint32_t count)
{
	const struct sprl_emmc_window w = {first_lba, count};

	return sprl_emmc_set_write_windows(&w, 1);
}
/* Write n blocks starting at block lba: CRC16 sent, CRC status token checked, busy + CMD13
 * waited. SPIM bus: n > 1 is one CMD25 burst (+ CMD12); a failed burst is stopped and the
 * rest written block by block (CMD24). -EPERM (nothing written) if the blocks are not all
 * inside one write window. 0 or -errno.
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

/* n blocks at lba inside one of the k windows w (pure, host-tested). */
static inline bool sprl_emmc_windows_ok(const struct sprl_emmc_window *w, uint32_t k,
					uint32_t lba, uint32_t n)
{
	for (uint32_t i = 0; i < k; i++) {
		if (sprl_emmc_window_ok(w[i].first, w[i].count, lba, n)) {
			return true;
		}
	}
	return false;
}

/* eMMC supply off, reset asserted. */
void sprl_emmc_off(void);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_EMMC_H_ */
