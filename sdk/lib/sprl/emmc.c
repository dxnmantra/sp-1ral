/*
 * eMMC driver, all GPIO bit-bang, 1-bit bus (CONFIG_SPRL_EMMC, sprl/emmc.h).
 * Moved from launcher/src/emmc.c (read path unchanged); the CMD24 write path is new.
 *
 * Read path ported (C, trimmed) from storagethingies EmmcDriver.cpp = sp1-midi
 * subsys/storage/emmc/EmmcDriver.cpp (identical files, MIT; local copies in
 * ref/sp-1/assets/). Hardware facts used, all from that source:
 *   - P0.06 CLK, P0.07 DAT0, P0.08 CMD [EmmcDriver.hpp:20-24, 136-138;
 *     ref references/08-emmc-storage.md:24-28]
 *   - supply P0.14 (active high), reset P1.08 (active low) = sp1.dts &emmc node
 *   - power-up: supply on, reset 1 ms, release, 5 ms [EmmcDriver.cpp pin_init]
 *   - CMD0 after 80 clocks; CMD1 arg 0x40FF8080 polled until bit 31, <=1000 tries;
 *     CMD2; CMD3 RCA 0x5A7E; CMD9; CMD7; CMD8 EXT_CSD (SEC_COUNT = bytes 212..215 LE);
 *     CMD16 512 [EmmcDriver.cpp smf_* states, cmd*_ functions]
 *   - command bits change while CLK is low, card samples on the rising edge; replies
 *     and data are sampled while CLK is high; 8 clocks after each command; 16 clocks
 *     after a data block [EmmcDriver.cpp send_command, wait_for_data_start, cmd17]
 *   - CMD13 SEND_STATUS arg RCA << 16, CMD12 STOP_TRANSMISSION arg 0
 *     [EmmcDriver.cpp:988-1001]
 * Changes from the source: no PWM0/PPI, no SMF. Data is read by bit-banging DAT0, the
 * same sample point the source uses for its start-bit and response loops, with single-block
 * CMD17; CONFIG_SPRL_EMMC_SPIM adds the SPIM3 data path and CMD18/CMD25 bursts (below).
 * UNVERIFIED on hardware: the bit-bang data read (the source only ever reads data via
 * SPIM3 at 32 MHz, CONFIG=2 = CPHA trailing edge). Every data block's CRC16 is checked
 * and a bad block is re-read, so a sampling problem shows up as -EIO, not as wrong data.
 *
 * Write path (CMD24, single block). The reference code has NO write path
 * [ref references/08-emmc-storage.md "Write path (status)": not implemented], so these
 * come from elsewhere:
 *   - CMD24 = WRITE_SINGLE_BLOCK, CMD13 = SEND_STATUS, R1 error flags, READY_FOR_DATA
 *     (bit 8), CURRENT_STATE (bits 9-12), TRAN = 4 [zephyr include/zephyr/sd/sd_spec.h]
 *   - after the write: wait while the card holds DAT0 low (busy), then CMD13 until
 *     READY_FOR_DATA and TRAN, 125 us between polls [zephyr subsys/sd/sd_ops.c
 *     sdmmc_wait_ready / sdmmc_read_status]
 *   - CRC status token "010" = data accepted [zephyr drivers/sdhc/sdhc_numaker.c:35
 *     SDH_INTSTS_CRCSTS_OK = 2; drivers/sdhc/rcar_mmc.c:283 "CRC status 0b010"]
 *   - data CRC16 = crc16_itu_t(0, block) [launcher/src/core.h lk_crc16 note; zephyr
 *     drivers/sdhc/sdhc_spi.c uses it for the same SD/MMC data-block CRC]
 *   - NO SOURCE IN THE REPO for the bus framing: DAT0 high >= 2 clocks (Nwr) before the
 *     start bit (0), 4096 data bits MSB first, 16 CRC bits, end bit (1); CRC status
 *     token = start bit 0, 3 status bits, end bit 1, sent by the card a few clocks after
 *     the end bit. That is the JEDEC JESD84 (e-MMC) bus protocol from memory, not
 *     checked against the document. UNVERIFIED on hardware.
 *   Any failed try (no response, rejected or missing token, busy timeout) polls CMD13
 *   until the card is back in TRAN (CMD12 if it still waits for data, keep polling while
 *   it programs) and only then retries the block (3 tries). One deadline per block,
 *   SPRL_EMMC_WRITE_BLOCK_MAX_MS, covers it all. The installer's COMMIT re-reads
 *   the whole body and checks its sha256 before writing the header, so a silent bad
 *   write is caught there.
 *   Built only with CONFIG_SPRL_EMMC_WRITE, and refuses any block outside the window
 *   set by sprl_emmc_set_write_windows() (lib/sprl/emmc_win.c).
 *
 * SPIM3 data path (CONFIG_SPRL_EMMC_SPIM), ported from chattock/sp1-tape-looper
 * firmware/src/sp1_emmc.c @ 5c5835d (MIT, Copyright 2026 chattock; its protocol logic from
 * Tim Knapen's SP-1-dev emmc.c, MIT; notices in sdk/THIRD_PARTY.md):
 *   - SPIM3 (the only SPIM above 8 MHz) clocks DAT0 at 16 or 32 MHz, MSB first, mode 0
 *     (CONFIG = 0), ORC 0xFF; SCK = P0.06, MOSI or MISO = P0.07 attached per transfer, no CSN;
 *     disabled between transfers, so the pins fall back to their GPIO latches and the
 *     bit-banged phases go on unchanged [looper spim_data_init, spim_xfer]
 *   - read: the start bit is hunted bit-banged; then 512 data bytes + CRC16 are exactly
 *     byte-aligned: RX DMA of the 512 data bytes, then of the 2 CRC bytes, then the end bit
 *     by hand [read_data_block; the looper does one 514-byte DMA]
 *   - write: one TX DMA of 0xFF (Nwr) | 0xFE (7 idle bits + start bit) | 512 data | CRC16,
 *     ending on the CRC's last bit, the end bit by hand, then the CRC status token and busy
 *     bit-banged as before [write_data_block]
 *   - multi-block: CMD23 (count) + CMD18, one end bit per block, 16 clocks after the
 *     burst, no CMD12 after a good burst [emmc_read_blocks_raw]; CMD25 + per-block data +
 *     CMD12 + busy wait [emmc_write_blocks]
 *   - nRF52840 errata 198 (SPIM3 TX can be corrupted by CPU or other EasyDMA access to the
 *     same RAM block): nrfx_spim.c's register workaround around every TX DMA (spim_xfer); the
 *     looper relied on the CRC layer alone, which on hardware cost retries under USB traffic
 * Changes from the looper: wall-clock bounds and WDT feeding from this driver (the DMA wait
 * is bounded too), the last try of every block bit-banged (the proven path), a failed burst
 * stopped and finished block by block, no HPI / cache / async paths. UNVERIFIED on our SDK
 * on hardware: apps/emmcbench measures it.
 *
 * Timeouts are wall-clock (k_uptime), not clock counts: slow mode makes a clock ~2 us. The
 * bit-banged waits read the clock every 64 bus clocks, not every clock (a k_uptime_get() costs
 * more than a clock).
 *
 * CPU while reading (CONFIG_SPRL_EMMC_SPIM): the calling thread sleeps on the SPIM3 END
 * interrupt during a block's 512-byte RX DMA, so lower-priority threads run. The 2 CRC bytes
 * follow in a short polled DMA (0.5 us of wire: a sleep would cost more), so the data lands in
 * the caller's buffer without a copy. TX stays polled (anomaly 198: a sleeping CPU lets other
 * threads touch RAM during the DMA). A start bit the card has not sent after SPIN_CLKS
 * clocks is polled once per tick, the clock stopped, so a slow card costs no CPU. The start
 * bit hunt stays bit by bit: a burst's next block may follow the end bit at once, so a byte
 * wide DMA hunt would clock away data. The block CRC uses a 512-byte RAM table (emmc_crc.h),
 * the bit-banged clock is inlined. The launcher (no SPIM) keeps crc16_itu_t and the
 * out-of-line clock.
 *
 * CPU while writing: the TX DMA stays polled, with nrfx_spim.c's errata 198 workaround (the
 * undocumented 0x40000E00 set for the DMA's RAM blocks). The card's busy after a block reads the clock every 64 bus clocks and
 * sleeps a tick per poll once it lasts (busy_wait); CMD13 polls sleep 125 us between tries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <hal/nrf_gpio.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>
#include "emmc_win.h"

#define PIN_CLK  6
#define PIN_DAT0 7
#define PIN_CMD  8
#define CLK      (1u << PIN_CLK)
#define DAT      (1u << PIN_DAT0)
#define CMD      (1u << PIN_CMD)
#define RCA      0x5A7Eu
/* Bounds, not spec numbers (no datasheet for this card in the repo): generous enough
 * for slow mode, short enough that a dead card fails in about 2 s, not ~25 s.
 */
#define RESP_MS     10   /* command -> response start bit */
#define DATA_MS     250  /* read command -> data start bit */
#define INIT_MS     1500 /* CMD1 until the card reports ready */
#define TOKEN_CLKS  32  /* write: end bit -> CRC status start bit (bound) */
#define TRIES       3    /* per data block (timeout or CRC mismatch) */
#define SPIN_CLKS   128  /* start bit hunt: clocks polled before it sleeps between polls */

#ifdef CONFIG_SPRL_EMMC_SPIM
#include "emmc_crc.h"
#define BLK_CRC(b) emmc_crc(b, SPRL_EMMC_BLOCK)
#define BB_INLINE  ALWAYS_INLINE /* ~0.3 us a bit-banged clock, not ~1 us */
#else
#define BLK_CRC(b) crc16_itu_t(0, b, SPRL_EMMC_BLOCK)
#define BB_INLINE  inline
#endif

static const struct gpio_dt_spec supply = GPIO_DT_SPEC_GET(DT_NODELABEL(emmc), supply_gpios);
static const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(DT_NODELABEL(emmc), reset_gpios);

static bool fast; /* slow (<= 500 kHz) until identified, like the source's fast_tx flag */
static enum sprl_emmc_bus bus = SPRL_EMMC_BITBANG;
static struct sprl_emmc_stats stats;

/* Tries 0 .. TRIES-2 use the bus; the last one is always bit-banged. */
static inline bool use_spim(int t)
{
	return bus != SPRL_EMMC_BITBANG && t < TRIES - 1;
}

#ifdef CONFIG_SPRL_EMMC_SPIM
#define SPIM_M16    0x0A000000u /* nRF52840 PS SPIM FREQUENCY */
#define SPIM_M32    0x14000000u
#define SPIM_NC     0xFFFFFFFFu /* PSEL disconnected */
#define SPIM_MAX_US 5000u       /* 516 bytes take 258 us at 16 MHz */
#define SPIM_PRIO   5           /* END only wakes the reader */
#ifdef CONFIG_SPRL_EMMC_WRITE
static uint8_t dma[2 + SPRL_EMMC_BLOCK + 2] __aligned(4); /* TX: Nwr, start, data, CRC */
#endif
static uint8_t crc_rx[2];
static bool spim_ready; /* SPIM3 set up by init (the emulator has no SPIM3: untouched before) */
static K_SEM_DEFINE(spim_end, 0, 1);

static void spim_isr(const void *arg)
{
	ARG_UNUSED(arg);
	NRF_SPIM3->INTENCLR = SPIM_INTENCLR_END_Msk; /* the thread reads and clears the event */
	k_sem_give(&spim_end);
}

/* One DMA transfer with DAT0 attached as MOSI (tx) or MISO (rx). Bounded: a transfer that
 * does not end in SPIM_MAX_US is stopped. A read of more than 8 bytes sleeps on the END
 * interrupt; TX and short reads poll (see the top of the file).
 */
static bool spim_xfer(const uint8_t *tx, uint32_t txn, uint8_t *rx, uint32_t rxn)
{
	bool irq = !tx && rxn > 8;

	NRF_SPIM3->PSEL.MOSI = tx ? PIN_DAT0 : SPIM_NC;
	NRF_SPIM3->PSEL.MISO = rx ? PIN_DAT0 : SPIM_NC;
	NRF_SPIM3->FREQUENCY = bus == SPRL_EMMC_M32 ? SPIM_M32 : SPIM_M16;
	NRF_SPIM3->ENABLE = 7;
	NRF_SPIM3->TXD.PTR = (uint32_t)tx;
	NRF_SPIM3->TXD.MAXCNT = tx ? txn : 0;
	NRF_SPIM3->RXD.PTR = (uint32_t)rx;
	NRF_SPIM3->RXD.MAXCNT = rx ? rxn : 0;
	NRF_SPIM3->EVENTS_END = 0;
	NRF_SPIM3->EVENTS_STOPPED = 0;
	if (irq) {
		k_sem_reset(&spim_end);
		NRF_SPIM3->INTENSET = SPIM_INTENSET_END_Msk;
	}
	/* nRF52840 errata 198 (SPIM3 TX data corrupted when the CPU or another EasyDMA, e.g.
	 * USBD, touches the TX buffer's RAM block during the transfer): nrfx_spim.c's workaround,
	 * the TX buffer's RAM blocks set in 0x40000E00 for the transfer, the old value restored.
	 * RAM0..7 = 8 KiB blocks (bits 0..7), RAM8 from 0x20010000 = bit 8.
	 */
	volatile uint32_t *const a198 = (volatile uint32_t *)0x40000E00;
	const uint32_t a198_old = tx ? *a198 : 0;

	if (tx) {
		uint32_t s = (uint32_t)tx, e = s + txn - 1;

		*a198 = (s >= 0x20010000u ? BIT(8) : BIT((s >> 13) & 7)) |
			(e >= 0x20010000u ? BIT(8) : BIT((e >> 13) & 7));
	}
	NRF_SPIM3->TASKS_START = 1;

	bool done;

	if (irq) {
		(void)k_sem_take(&spim_end, K_USEC(SPIM_MAX_US));
		NRF_SPIM3->INTENCLR = SPIM_INTENCLR_END_Msk;
		done = false; /* decided by the event below */
	} else {
		uint32_t t0 = k_cycle_get_32(), lim = k_us_to_cyc_ceil32(SPIM_MAX_US);

		while (!(done = NRF_SPIM3->EVENTS_END) && k_cycle_get_32() - t0 <= lim) {
		}
	}
	if (!done && !NRF_SPIM3->EVENTS_END) { /* re-read: preempted past lim after the end */
		NRF_SPIM3->TASKS_STOP = 1;
		for (int i = 0; i < 100 && !NRF_SPIM3->EVENTS_STOPPED; i++) {
			k_busy_wait(1);
		}
	} else {
		done = true;
	}
	NRF_SPIM3->EVENTS_END = 0;
	NRF_SPIM3->ENABLE = 0;
	if (tx) {
		*a198 = a198_old;
	}
	return done;
}
#endif

int sprl_emmc_set_bus(enum sprl_emmc_bus b)
{
	if (b != SPRL_EMMC_BITBANG && (!IS_ENABLED(CONFIG_SPRL_EMMC_SPIM) || b > SPRL_EMMC_M32)) {
		return -ENOTSUP;
	}
#ifdef CONFIG_SPRL_EMMC_SPIM
	if (b != SPRL_EMMC_BITBANG && !spim_ready) {
		return -ENODEV; /* no card identified yet */
	}
#endif
	bus = b;
	return 0;
}

void sprl_emmc_stats(struct sprl_emmc_stats *s, bool clear)
{
	*s = stats;
	if (clear) {
		stats = (struct sprl_emmc_stats){0};
	}
}

static BB_INLINE void half(void)
{
	if (fast) {
		__NOP(); __NOP(); __NOP(); __NOP();
	} else {
		k_busy_wait(1); /* source clk_delay() */
	}
}

/* one clock; returns the line state sampled while CLK is high */
static BB_INLINE uint32_t clk(void)
{
	NRF_P0->OUTSET = CLK;
	half();
	uint32_t in = NRF_P0->IN;

	NRF_P0->OUTCLR = CLK;
	half();
	return in;
}

static void clks(int n)
{
	while (n--) {
		(void)clk();
	}
}

static void pin_dir(uint32_t pin, bool out)
{
	if (out) {
		nrf_gpio_cfg(pin, NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_DISCONNECT,
			     NRF_GPIO_PIN_NOPULL, NRF_GPIO_PIN_H0H1, NRF_GPIO_PIN_NOSENSE);
		NRF_P0->OUTSET = BIT(pin);
	} else {
		nrf_gpio_cfg_input(pin, NRF_GPIO_PIN_PULLUP);
	}
}

/* Drive one bit on a line (set while CLK is low), then clock it in. */
static inline void put_bit(uint32_t mask, bool one)
{
	if (one) {
		NRF_P0->OUTSET = mask;
	} else {
		NRF_P0->OUTCLR = mask;
	}
	(void)clk();
}

/* Send a command; resp_bits = 0 (none), 48 (R1/R3) or 136 (R2). resp gets the whole
 * frame from the start bit on, as in the source (status = resp[1..4]).
 */
static int command(uint8_t idx, uint32_t arg, uint8_t *resp, int resp_bits)
{
	uint8_t f[6] = {0x40 | (idx & 0x3F), arg >> 24, arg >> 16, arg >> 8, arg};

	sprl_wdt_feed(); /* every eMMC wait is bounded below; this bounds the gaps */
	f[5] = crc7_be(0, f, 5) | 1; /* CRC7 in bits 7..1, end bit (sdhc_spi.c:419) */
	for (int i = 0; i < 48; i++) {
		put_bit(CMD, (f[i / 8] >> (7 - i % 8)) & 1);
	}
	if (resp_bits == 0) {
		clks(8);
		return 0;
	}

	pin_dir(PIN_CMD, false);
	int64_t end = k_uptime_get() + RESP_MS;

	for (uint32_t n = 1; clk() & CMD; n++) {
		if (n % 64 == 0 && k_uptime_get() > end) {
			pin_dir(PIN_CMD, true);
			return -ETIMEDOUT;
		}
	}
	memset(resp, 0, (resp_bits + 7) / 8);
	for (int b = 1; b < resp_bits; b++) {
		if (clk() & CMD) {
			resp[b / 8] |= 0x80 >> (b % 8);
		}
	}
	pin_dir(PIN_CMD, true);
	clks(8);
	return 0;
}

static uint32_t r1(const uint8_t *resp)
{
	return (uint32_t)resp[1] << 24 | resp[2] << 16 | resp[3] << 8 | resp[4];
}

/* After a read command: wait for the DAT0 start bit, then 512 data bytes, their CRC16, the
 * end bit and `trail` more clocks (16 in all after a single block, as in the source; 1
 * between the blocks of a burst, whose next start bit may follow at once).
 */
static int data_block(uint8_t *buf, bool spim, int trail)
{
	int64_t end = k_uptime_get() + DATA_MS;
	uint16_t crc = 0;
	int err;

	sprl_wdt_feed(); /* a burst sends one command for up to n blocks */
	for (uint32_t n = 1; clk() & DAT; n++) {
		if (n % 64 != 0) {
			continue;
		}
		if (k_uptime_get() > end) {
			clks(16);
			stats.timeouts++;
			return -ETIMEDOUT;
		}
		if (n >= SPIN_CLKS) {
			k_usleep(1); /* one tick, clock stopped: the card keeps preparing the data */
		}
	}
#ifdef CONFIG_SPRL_EMMC_SPIM
	if (spim) {
		/* data straight into buf (a read buffer is RAM), then the CRC */
		if (!spim_xfer(NULL, 0, buf, SPRL_EMMC_BLOCK) || !spim_xfer(NULL, 0, crc_rx, 2)) {
			clks(16);
			stats.timeouts++;
			return -ETIMEDOUT;
		}
		crc = (uint16_t)(crc_rx[0] << 8 | crc_rx[1]);
	} else
#endif
	{
		ARG_UNUSED(spim);
		for (int i = 0; i < SPRL_EMMC_BLOCK; i++) {
			uint8_t v = 0;

			for (int b = 0; b < 8; b++) {
				v = (v << 1) | ((clk() >> PIN_DAT0) & 1);
			}
			buf[i] = v;
		}
		for (int b = 0; b < 16; b++) {
			crc = (crc << 1) | ((clk() >> PIN_DAT0) & 1);
		}
	}
	clks(1 + trail); /* end bit */
	err = BLK_CRC(buf) == crc ? 0 : -EILSEQ;
	if (err) {
		stats.crc_errors++;
	}
	return err;
}

/* One block: command + data, re-tried on timeout or CRC mismatch, from try t0 (a burst that
 * failed on this block counts as try 0). The last try is bit-banged.
 */
static int read_block(uint8_t idx, uint32_t arg, uint8_t *buf, int t0)
{
	uint8_t resp[6];
	int err = -EIO;

	for (int t = t0; t < TRIES && err; t++) {
		if (t == TRIES - 1 && bus != SPRL_EMMC_BITBANG) {
			stats.fallbacks++;
		}
		err = command(idx, arg, resp, 48) ? -EIO : data_block(buf, use_spim(t), 15);
	}
	return err;
}

#ifdef CONFIG_SPRL_EMMC_SPIM
/* n >= 2 blocks: CMD23 (count) + CMD18, then the data blocks back to back. A failure stops
 * the burst (CMD12) and the rest is read block by block (CMD17).
 */
static int read_burst(uint32_t lba, uint8_t *buf, uint32_t n)
{
	uint8_t resp[6];
	uint32_t i = 0;
	int err = command(23, n, resp, 48) || (r1(resp) & SD_R1_ERR_FLAGS) ||
				  command(18, lba, resp, 48) || (r1(resp) & SD_R1_ERR_FLAGS)
			  ? -EIO
			  : 0;

	while (!err && i < n) {
		err = data_block(buf + i * SPRL_EMMC_BLOCK, true, 0);
		i += !err;
	}
	if (!err) {
		clks(15);
		return 0;
	}
	stats.burst_aborts++;
	(void)command(12, 0, resp, 48); /* STOP_TRANSMISSION */
	for (uint32_t j = i; j < n; j++) {
		if (read_block(17, lba + j, buf + j * SPRL_EMMC_BLOCK, j == i)) {
			return -EIO;
		}
	}
	return 0;
}
#endif

#ifdef CONFIG_SPRL_EMMC_WRITE
/* CMD13 until READY_FOR_DATA in TRAN (zephyr sd_ops.c sdmmc_wait_ready). States from
 * zephyr include/zephyr/sd/sd_spec.h enum sd_r1_current_state: TRANSFER 4,
 * RECIVE_DATA 6 (sic; still waiting for data: CMD12 ends it), PROGRAM 7 (programming:
 * keep polling). Any other state: -EIO. An R1 error flag seen on the way is reported
 * (-EIO) once the card is back in TRAN. Wall-clock bounded by end, WDT fed (command()).
 */
static int wait_tran_poll(int64_t end)
{
	uint8_t resp[6];
	int err = 0;

	for (;;) {
		if (command(SD_SEND_STATUS, RCA << 16, resp, 48) == 0) {
			uint32_t st = r1(resp), s = SD_R1_CURRENT_STATE(st);

			if (st & SD_R1_ERR_FLAGS) {
				err = -EIO;
			}
			if (s == SDMMC_R1_TRANSFER && (st & SD_R1_RDY_DATA)) {
				return err;
			}
			if (s == SDMMC_R1_RECIVE_DATA) {
				(void)command(12, 0, resp, 48); /* STOP_TRANSMISSION */
			} else if (s != SDMMC_R1_PROGRAM && s != SDMMC_R1_TRANSFER) {
				return -EIO;
			}
		}
		if (k_uptime_get() > end) {
			return -ETIMEDOUT;
		}
		k_usleep(125); /* the card programs on its own: nothing to clock */
	}
}

static int wait_tran(int64_t end)
{
	uint32_t t0 = k_cycle_get_32();
	int err = wait_tran_poll(end);

	stats.card_wait_cyc += k_cycle_get_32() - t0;
	return err;
}

/* While the card holds DAT0 low (programming), then 8 clocks. The clock and the WDT are read
 * every 64 bus clocks, not every clock; a card still busy after BUSY_SPIN_CLKS clocks is polled
 * once per tick with the clock stopped (as the read path's start bit hunt), so a long program
 * costs no CPU. NO SOURCE IN THE REPO that an e-MMC programs on with CLK stopped during busy
 * (JESD84 from memory); the next poll clocks it again either way, and the deadline holds.
 */
#define BUSY_SPIN_CLKS 1024 /* ~0.3 ms of fast clocks before sleeping */

static int busy_wait(int64_t end)
{
	uint32_t t0 = k_cycle_get_32();
	int err = 0;

	for (uint32_t n = 1; !(clk() & DAT); n++) {
		if (n % 64 != 0) {
			continue;
		}
		sprl_wdt_feed();
		if (k_uptime_get() > end) {
			stats.timeouts++;
			err = -ETIMEDOUT;
			break;
		}
		if (n >= BUSY_SPIN_CLKS) {
			k_usleep(1); /* one tick */
		}
	}
	stats.card_wait_cyc += k_cycle_get_32() - t0;
	if (!err) {
		clks(8);
	}
	return err;
}

/* One data block out (after CMD24, or inside a CMD25 burst): Nwr, start bit, data, CRC16,
 * end bit, then the card's CRC status token and its busy. Every wait ends by `end`.
 */
static int data_out(const uint8_t *buf, bool spim, int64_t end)
{
	uint16_t crc = BLK_CRC(buf);
	int i, st = 0;

	pin_dir(PIN_DAT0, true); /* high */
#ifdef CONFIG_SPRL_EMMC_SPIM
	if (spim) {
		dma[0] = 0xFF; /* Nwr */
		dma[1] = 0xFE; /* 7 idle bits + start bit */
		memcpy(dma + 2, buf, SPRL_EMMC_BLOCK);
		dma[2 + SPRL_EMMC_BLOCK] = (uint8_t)(crc >> 8);
		dma[3 + SPRL_EMMC_BLOCK] = (uint8_t)crc;
		if (!spim_xfer(dma, sizeof(dma), NULL, 0)) {
			pin_dir(PIN_DAT0, false);
			stats.timeouts++;
			return -ETIMEDOUT;
		}
	} else
#endif
	{
		ARG_UNUSED(spim);
		clks(2);         /* Nwr */
		put_bit(DAT, 0); /* start bit */
		for (i = 0; i < SPRL_EMMC_BLOCK; i++) {
			for (int b = 7; b >= 0; b--) {
				put_bit(DAT, (buf[i] >> b) & 1);
			}
		}
		for (int b = 15; b >= 0; b--) {
			put_bit(DAT, (crc >> b) & 1);
		}
	}
	put_bit(DAT, 1); /* end bit */
	pin_dir(PIN_DAT0, false);

	/* CRC status token: start bit 0, 3 status bits, end bit 1 */
	for (i = 0; i < TOKEN_CLKS && (clk() & DAT); i++) {
	}
	if (i < TOKEN_CLKS) {
		for (int b = 0; b < 3; b++) {
			st = (st << 1) | ((clk() >> PIN_DAT0) & 1);
		}
		(void)clk(); /* end bit */
	}
	if (st != 0x2) { /* no token, or not "010" accepted */
		stats.crc_errors++;
		return -EILSEQ;
	}
	return busy_wait(end);
}

/* One CMD24 try; every wait ends by `end`. Leaves the card in any state on error: the
 * caller settles it with wait_tran() before a retry.
 */
static int write_once(uint32_t lba, const uint8_t *buf, bool spim, int64_t end)
{
	uint8_t resp[6];
	int err;

	if (command(SD_WRITE_SINGLE_BLOCK, lba, resp, 48) || (r1(resp) & SD_R1_ERR_FLAGS)) {
		return -EIO;
	}
	err = data_out(buf, spim, end);
	return err ? err : wait_tran(end);
}
#endif /* CONFIG_SPRL_EMMC_WRITE */

void sprl_emmc_off(void)
{
	/* Release the bus first (input, disconnected, no pull): a driven CMD or a pulled-up
	 * DAT0 would back-power the card's I/O through its ESD diodes once VCCQ is gone,
	 * and GPIO state is kept through SYSTEM_OFF.
	 */
#ifdef CONFIG_SPRL_EMMC_SPIM
	if (spim_ready) {
		NRF_SPIM3->ENABLE = 0;
		NRF_SPIM3->PSEL.SCK = SPIM_NC;
		spim_ready = false;
	}
#endif
	bus = SPRL_EMMC_BITBANG;
	nrf_gpio_cfg_default(PIN_CLK);
	nrf_gpio_cfg_default(PIN_CMD);
	nrf_gpio_cfg_default(PIN_DAT0);
	(void)gpio_pin_configure_dt(&supply, GPIO_OUTPUT_INACTIVE);
	(void)gpio_pin_configure_dt(&rst, GPIO_OUTPUT_ACTIVE);
}

int sprl_emmc_init(uint32_t *blocks)
{
#if defined(CONFIG_SPRL_EMMC_SPIM) && defined(CONFIG_SPRL_EMMC_WRITE)
	uint8_t *ext_csd = dma; /* the write path's block: idle until init is done (512 B of RAM) */
#else
	static uint8_t ext_csd[SPRL_EMMC_BLOCK];
#endif
	uint8_t resp[17];
	int i;

	if (!gpio_is_ready_dt(&supply) || !gpio_is_ready_dt(&rst)) {
		return -ENODEV;
	}
	fast = false;
	bus = SPRL_EMMC_BITBANG; /* identification and EXT_CSD: bit-banged */
#ifdef CONFIG_SPRL_EMMC_SPIM
	emmc_crc_init(); /* before the EXT_CSD read's CRC */
#endif
	(void)gpio_pin_configure_dt(&supply, GPIO_OUTPUT_ACTIVE);
	(void)gpio_pin_configure_dt(&rst, GPIO_OUTPUT_ACTIVE); /* reset asserted */
	k_msleep(1);
	(void)gpio_pin_set_dt(&rst, 0);
	k_msleep(5);
	nrf_gpio_cfg(PIN_CLK, NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_DISCONNECT,
		     NRF_GPIO_PIN_NOPULL, NRF_GPIO_PIN_H0H1, NRF_GPIO_PIN_NOSENSE);
	NRF_P0->OUTCLR = CLK;
	pin_dir(PIN_CMD, true);
	pin_dir(PIN_DAT0, false);

	clks(80);
	(void)command(0, 0, NULL, 0);
	int64_t end = k_uptime_get() + INIT_MS;
	bool ready = false;

	for (i = 0; !ready && k_uptime_get() < end; i++) {
		ready = command(1, 0x40FF8080u, resp, 48) == 0 && (r1(resp) & BIT(31));
		if (!ready) {
			k_busy_wait(i < 30 ? 100 : 1000);
		}
	}
	if (!ready || command(2, 0, resp, 136) || command(3, RCA << 16, resp, 48) ||
	    command(9, RCA << 16, resp, 136)) {
		return -EIO;
	}
	for (i = 0; i < 100 && command(7, RCA << 16, resp, 48); i++) {
		k_busy_wait(100);
	}
	if (i == 100 || read_block(8, 0, ext_csd, 0)) {
		return -EIO;
	}
	*blocks = sys_get_le32(&ext_csd[212]); /* SEC_COUNT */
	if (command(16, SPRL_EMMC_BLOCK, resp, 48)) {
		return -EIO;
	}
	fast = true;
#ifdef CONFIG_SPRL_EMMC_SPIM
	NRF_SPIM3->ENABLE = 0;
	NRF_SPIM3->PSEL.SCK = PIN_CLK;
	NRF_SPIM3->PSEL.MOSI = SPIM_NC;
	NRF_SPIM3->PSEL.MISO = SPIM_NC;
	NRF_SPIM3->PSEL.CSN = SPIM_NC;
	NRF_SPIM3->CONFIG = 0; /* MSB first, CPOL 0, CPHA 0 */
	NRF_SPIM3->ORC = 0xFF;
	NRF_SPIM3->INTENCLR = 0xFFFFFFFFu;
	IRQ_CONNECT(SPIM3_IRQn, SPIM_PRIO, spim_isr, NULL, 0);
	irq_enable(SPIM3_IRQn);
	spim_ready = true;
	bus = SPRL_EMMC_M16;
#endif
	return 0;
}

int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n)
{
#ifdef CONFIG_SPRL_EMMC_SPIM
	if (n > 1 && bus != SPRL_EMMC_BITBANG) {
		return read_burst(lba, buf, n) ? -EIO : 0;
	}
#endif
	for (uint32_t i = 0; i < n; i++, buf += SPRL_EMMC_BLOCK) {
		if (read_block(17, lba + i, buf, 0)) {
			return -EIO;
		}
	}
	return 0;
}

#ifdef CONFIG_SPRL_EMMC_WRITE
/* Per block: tries until SPRL_EMMC_WRITE_BLOCK_MAX_MS - SETTLE_MS, the rest kept for
 * wait_tran() to see the card leave RCV/PRG. A retry is sent only from TRAN (a CMD24
 * to a programming card is ignored). The last CMD13 can overrun `end` by
 * one response wait (RESP_MS), so `end` is that much short of the bound.
 */
#define SETTLE_MS 300

static int64_t block_end(void)
{
	return k_uptime_get() + SPRL_EMMC_WRITE_BLOCK_MAX_MS - RESP_MS;
}

/* CMD24 tries t0.. for one block until `end`; the last try is bit-banged. */
static int write_block(uint32_t lba, const uint8_t *buf, int64_t end, int t0)
{
	int err;

	for (int t = t0;; t++) {
		if (t == TRIES - 1 && bus != SPRL_EMMC_BITBANG) {
			stats.fallbacks++;
		}
		err = write_once(lba, buf, use_spim(t), end - SETTLE_MS);
		if (!err || wait_tran(end) || t >= TRIES - 1 || k_uptime_get() > end - SETTLE_MS) {
			return err;
		}
	}
}

#ifdef CONFIG_SPRL_EMMC_SPIM
/* n >= 2 blocks: CMD25, the data blocks, CMD12 + busy. A failed block stops the burst and
 * the rest is written block by block (the failed one keeps its deadline and counts the
 * burst as its first try). A failed stop rewrites the whole range block by block.
 */
static int write_burst(uint32_t lba, const uint8_t *buf, uint32_t n)
{
	uint8_t resp[6];
	uint32_t i = 0;
	int64_t end = block_end();
	int err = command(25, lba, resp, 48) || (r1(resp) & SD_R1_ERR_FLAGS) ? -EIO : 0;

	while (!err && i < n) {
		err = data_out(buf + i * SPRL_EMMC_BLOCK, true, end - SETTLE_MS);
		if (!err && ++i < n) {
			end = block_end();
		}
	}
	(void)command(12, 0, resp, 48); /* STOP_TRANSMISSION (R1b) */
	if (!err) {
		err = busy_wait(end);
		err = err ? err : wait_tran(end);
		if (!err) {
			return 0;
		}
		i = 0; /* unknown which blocks the card kept */
		end = block_end();
	} else {
		(void)wait_tran(end);
	}
	stats.burst_aborts++;
	for (uint32_t j = i; j < n; j++) {
		err = write_block(lba + j, buf + j * SPRL_EMMC_BLOCK, j == i ? end : block_end(),
				  j == i);
		if (err) {
			return err;
		}
	}
	return 0;
}
#endif

int sprl_emmc_write(uint32_t lba, const uint8_t *buf, uint32_t n)
{
	if (!z_sprl_emmc_write_allowed(lba, n)) {
		return -EPERM;
	}
#ifdef CONFIG_SPRL_EMMC_SPIM
	if (n > 1 && bus != SPRL_EMMC_BITBANG) {
		return write_burst(lba, buf, n);
	}
#endif
	for (uint32_t i = 0; i < n; i++, buf += SPRL_EMMC_BLOCK) {
		int err = write_block(lba + i, buf, block_end(), 0);

		if (err) {
			return err;
		}
	}
	return 0;
}
#endif /* CONFIG_SPRL_EMMC_WRITE */
