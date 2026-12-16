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
 * Changes from the source: no SPIM3/PWM0/PPI. Data is read by bit-banging DAT0, the
 * same sample point the source uses for its start-bit and response loops. Single-block
 * CMD17 reads only (no CMD18/CMD23). No SMF. Slower, but no DMA/IRQ plumbing.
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
 *   set by sprl_emmc_set_write_window().
 *
 * Timeouts are wall-clock (k_uptime), not clock counts: slow mode makes a clock ~2 us.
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

static const struct gpio_dt_spec supply = GPIO_DT_SPEC_GET(DT_NODELABEL(emmc), supply_gpios);
static const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(DT_NODELABEL(emmc), reset_gpios);

static bool fast; /* slow (<= 500 kHz) until identified, like the source's fast_tx flag */

static inline void half(void)
{
	if (fast) {
		__NOP(); __NOP(); __NOP(); __NOP();
	} else {
		k_busy_wait(1); /* source clk_delay() */
	}
}

/* one clock; returns the line state sampled while CLK is high */
static inline uint32_t clk(void)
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

	while (clk() & CMD) {
		if (k_uptime_get() > end) {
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

/* After a read command: wait for the DAT0 start bit, then 512 data bytes, their CRC16
 * and 16 trailing clocks (end bit + recovery, as in the source).
 */
static int data_block(uint8_t *buf)
{
	int64_t end = k_uptime_get() + DATA_MS;
	uint16_t crc = 0;

	while (clk() & DAT) {
		if (k_uptime_get() > end) {
			clks(16);
			return -ETIMEDOUT;
		}
	}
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
	clks(16);
	return crc16_itu_t(0, buf, SPRL_EMMC_BLOCK) == crc ? 0 : -EILSEQ;
}

/* One block: command + data, re-tried on timeout or CRC mismatch. */
static int read_block(uint8_t idx, uint32_t arg, uint8_t *buf)
{
	uint8_t resp[6];
	int err = -EIO;

	for (int t = 0; t < TRIES && err; t++) {
		err = command(idx, arg, resp, 48) ? -EIO : data_block(buf);
	}
	return err;
}

#ifdef CONFIG_SPRL_EMMC_WRITE
/* CMD13 until READY_FOR_DATA in TRAN (zephyr sd_ops.c sdmmc_wait_ready). States from
 * zephyr include/zephyr/sd/sd_spec.h enum sd_r1_current_state: TRANSFER 4,
 * RECIVE_DATA 6 (sic; still waiting for data: CMD12 ends it), PROGRAM 7 (programming:
 * keep polling). Any other state: -EIO. An R1 error flag seen on the way is reported
 * (-EIO) once the card is back in TRAN. Wall-clock bounded by end, WDT fed (command()).
 */
static int wait_tran(int64_t end)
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
		k_busy_wait(125);
	}
}

/* One CMD24 try; every wait ends by `end`. Leaves the card in any state on error: the
 * caller settles it with wait_tran() before a retry.
 */
static int write_once(uint32_t lba, const uint8_t *buf, int64_t end)
{
	uint16_t crc = crc16_itu_t(0, buf, SPRL_EMMC_BLOCK);
	uint8_t resp[6];
	int i, st = 0;

	if (command(SD_WRITE_SINGLE_BLOCK, lba, resp, 48) || (r1(resp) & SD_R1_ERR_FLAGS)) {
		return -EIO;
	}
	pin_dir(PIN_DAT0, true); /* high */
	clks(2);                 /* Nwr */
	put_bit(DAT, 0);         /* start bit */
	for (i = 0; i < SPRL_EMMC_BLOCK; i++) {
		for (int b = 7; b >= 0; b--) {
			put_bit(DAT, (buf[i] >> b) & 1);
		}
	}
	for (int b = 15; b >= 0; b--) {
		put_bit(DAT, (crc >> b) & 1);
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
		return -EILSEQ;
	}
	while (!(clk() & DAT)) { /* busy: the card holds DAT0 low while programming */
		sprl_wdt_feed();
		if (k_uptime_get() > end) {
			return -ETIMEDOUT;
		}
	}
	clks(8);
	return wait_tran(end);
}
#endif /* CONFIG_SPRL_EMMC_WRITE */

void sprl_emmc_off(void)
{
	/* Release the bus first (input, disconnected, no pull): a driven CMD or a pulled-up
	 * DAT0 would back-power the card's I/O through its ESD diodes once VCCQ is gone,
	 * and GPIO state is kept through SYSTEM_OFF.
	 */
	nrf_gpio_cfg_default(PIN_CLK);
	nrf_gpio_cfg_default(PIN_CMD);
	nrf_gpio_cfg_default(PIN_DAT0);
	(void)gpio_pin_configure_dt(&supply, GPIO_OUTPUT_INACTIVE);
	(void)gpio_pin_configure_dt(&rst, GPIO_OUTPUT_ACTIVE);
}

int sprl_emmc_init(uint32_t *blocks)
{
	static uint8_t ext_csd[SPRL_EMMC_BLOCK];
	uint8_t resp[17];
	int i;

	if (!gpio_is_ready_dt(&supply) || !gpio_is_ready_dt(&rst)) {
		return -ENODEV;
	}
	fast = false;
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
	if (i == 100 || read_block(8, 0, ext_csd)) {
		return -EIO;
	}
	*blocks = sys_get_le32(&ext_csd[212]); /* SEC_COUNT */
	if (command(16, SPRL_EMMC_BLOCK, resp, 48)) {
		return -EIO;
	}
	fast = true;
	return 0;
}

int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++, buf += SPRL_EMMC_BLOCK) {
		/* CMD17 per block; CMD23+CMD18 if install time matters */
		if (read_block(17, lba + i, buf)) {
			return -EIO;
		}
	}
	return 0;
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

/* Per block: tries until SPRL_EMMC_WRITE_BLOCK_MAX_MS - SETTLE_MS, the rest kept for
 * wait_tran() to see the card leave RCV/PRG. A retry is sent only from TRAN (a CMD24
 * to a programming card is ignored). The last CMD13 can overrun `end` by
 * one response wait (RESP_MS), so `end` is that much short of the bound.
 */
#define SETTLE_MS 300

int sprl_emmc_write(uint32_t lba, const uint8_t *buf, uint32_t n)
{
	if (!sprl_emmc_window_ok(win_first, win_count, lba, n)) {
		return -EPERM;
	}
	for (uint32_t i = 0; i < n; i++, buf += SPRL_EMMC_BLOCK) {
		int64_t end = k_uptime_get() + SPRL_EMMC_WRITE_BLOCK_MAX_MS - RESP_MS;
		int err;

		/* CMD24 per block; CMD25 multi-block if push time matters */
		for (int t = 1;; t++) {
			err = write_once(lba + i, buf, end - SETTLE_MS);
			if (!err || wait_tran(end) || t == TRIES ||
			    k_uptime_get() > end - SETTLE_MS) {
				break;
			}
		}
		if (err) {
			return err;
		}
	}
	return 0;
}
#endif /* CONFIG_SPRL_EMMC_WRITE */
