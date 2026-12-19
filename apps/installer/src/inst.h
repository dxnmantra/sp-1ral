/*
 * Installer core: protocol + library writes, pure C (no Zephyr), docs/CONTRACTS.md §6.
 * Built into the installer app and into the host harness (apps/installer/tests/).
 * Reuses the launcher core (launcher/src/core.c) for crc32, sha256 and the header check,
 * so a slot the installer commits is exactly a slot the launcher accepts.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef INSTALLER_INST_H_
#define INSTALLER_INST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sprl/song.h>
#include <sprl/store.h>
#include "core.h"

#define INST_VERSION  "0.10.0"
#define INST_PROTO    9u /* 2: + STATUS (0x08); 3: + MOD_LIST/WRITE/COMMIT/ERASE (0x09-0x0C);
			  * 4: + SONG_INFO/WRITE/CRC, CAT_WRITE/COMMIT, REGION_READ (0x0D-0x12);
			  * 5: + STORE_READ/WRITE (0x13-0x14); 6: + STATS (0x15);
			  * 7: two write requests in flight (CONTRACTS §6), STATS cpu flag;
			  * 8: 1 KiB USB OUT transfers (host pads a frame ending on a full packet),
			  *    STATS phase flag;
			  * 9: + JAM_COMMIT (0x16)
			  */
#define INST_MAX_DATA 4096u                    /* WRITE payload, bytes */
#define INST_SONG_MAX 16384u                   /* SONG_WRITE / CAT_WRITE payload, bytes */
#define INST_CRC_MAX  4096u                    /* SONG_CRC blocks per request */
#define INST_READ_MAX 32u                      /* REGION_READ blocks per request */
#define INST_SLOT_BYTES (LK_SLOT_BLOCKS * LK_BLOCK)

/* CONTRACTS §6 command ids (response cmd = request cmd | 0x80) */
enum {
	INST_INFO = 0x01,
	INST_LIST = 0x02,
	INST_WRITE = 0x03,
	INST_COMMIT = 0x04,
	INST_ERASE = 0x05,
	INST_BOOT = 0x06,
	INST_EXIT = 0x07,
	INST_STATUS = 0x08,
	INST_MOD_LIST = 0x09, /* the 15 mod slots (CONTRACTS §9), proto 3 */
	INST_MOD_WRITE = 0x0A,
	INST_MOD_COMMIT = 0x0B,
	INST_MOD_ERASE = 0x0C,
	INST_SONG_INFO = 0x0D, /* sp-1ll song region + catalog (CONTRACTS §12), proto 4 */
	INST_SONG_WRITE = 0x0E,
	INST_SONG_CRC = 0x0F,
	INST_CAT_WRITE = 0x10,
	INST_CAT_COMMIT = 0x11,
	INST_REGION_READ = 0x12,
	INST_STORE_READ = 0x13, /* sp-1ll's app-store window (CONTRACTS §11), proto 5 */
	INST_STORE_WRITE = 0x14,
	INST_STATS = 0x15, /* transfer timing counters (CONTRACTS §6), proto 6 */
	INST_JAM_COMMIT = 0x16, /* sp-1ll's jam pool: a jam sent back (CONTRACTS §12.5), proto 9 */
};

/* The one app-store window the installer reaches: sp-1ll's (its tuning record). Owner =
 * crc32 of "sp-1ll" NUL-padded to 32 bytes (test_inst.c recomputes it).
 */
#define INST_STORE_OWNER 0xAE220575u

#define INST_STATUS_LEN    20u /* STATUS response payload */
#define INST_SONG_INFO_LEN 24u /* SONG_INFO response payload */
#define INST_STATS_N       14u /* STATS response: u32 counters in CONTRACTS §6 order */
#define INST_STATS_C       17u /* ... + 3 CPU counters with flag bit 1 (proto 7) */
#define INST_STATS_X       21u /* ... + 4 phase counters with flag bit 2 (proto 8) */
#define INST_MOD_LIST_LEN (SPRL_MOD_SLOTS * (1u + SPRL_MOD_HDR_SIZE)) /* 1455 B */

/* CONTRACTS §6 status codes */
enum {
	INST_OK = 0,
	INST_E_PACKET = 1,  /* bad crc32 / COBS / length / non-zero status byte */
	INST_E_CMD = 2,     /* unknown command */
	INST_E_ARG = 3,     /* bad slot, offset, length */
	INST_E_GUARD = 4,   /* the write guard refused the range */
	INST_E_IO = 5,      /* eMMC read/write/readback error */
	INST_E_NOCARD = 6,  /* eMMC init failed or card too small */
	INST_E_HEADER = 7,  /* COMMIT: header fails the launcher's check; MOD_COMMIT: header
			     * fails the mod check, or the body crc32 isn't the header's;
			     * CAT_/JAM_COMMIT: header, entries or the jam fail their check */
	INST_E_SHA = 8,     /* (MOD_)COMMIT: body on the eMMC doesn't hash to the header sha256 */
	INST_E_EMPTY = 9,   /* BOOT: slot has no valid header */
	INST_E_TAG = 10,    /* COMMIT: image has no valid app tag (CONTRACTS §3a) */
};

/* Packet = 4-byte head + payload + crc32. Largest request: SONG_WRITE (u32 block + 16 KiB);
 * largest response: LIST, 64 x (1 + 256).
 */
#define INST_REQ_MAX  (4u + 8u + INST_SONG_MAX + 4u)
#define INST_RESP_MAX (4u + LK_SLOTS * (1u + SPRL_IMG_HDR_SIZE) + 4u)
#define INST_COBS_MAX(n) ((n) + (n) / 254u + 2u)
#define INST_OUT_MAX  INST_COBS_MAX(INST_RESP_MAX) /* encoded response buffer */

struct inst_io {
	int (*read)(uint32_t lba, uint8_t *buf, uint32_t n);        /* n 512-byte blocks */
	int (*write)(uint32_t lba, const uint8_t *buf, uint32_t n); /* only via the guard */
	void (*stats)(uint32_t v[INST_STATS_X], bool clear);        /* STATS; NULL = all 0 */
	uint32_t (*clock)(void); /* cycle counter for the phase times below; NULL = none */
};

struct inst {
	const struct inst_io *io;
	uint32_t blocks;   /* card capacity in blocks; 0 = no usable card */
	int open_slot;     /* slot whose header was invalidated + read back since the last
			    * (MOD_)COMMIT/(MOD_)ERASE of any slot, -1 none; 0..63 = library
			    * slot, 64 + i = mod slot i. Cleared before a COMMIT's header write,
			    * so a failed COMMIT never leaves it set.
			    */
	uint8_t reboot;    /* set by BOOT: GPREGRET2 code to write before the reset */
	bool exit;         /* set by EXIT: sprl_exit() after the response */
	/* STATUS sources, set by the caller after inst_init(), only read here: the handoff
	 * block's launcher->app fields (CONTRACTS §2b; meaningful only if handoff_valid) and
	 * the launcher state page (§5), mapped read-only (NULL = none).
	 */
	bool handoff_valid;
	uint32_t boot_reason, image_slot;
	const struct sprl_lstate *lstate;
	/* receive state */
	size_t rx_len;
	bool rx_overflow;
	/* io->clock cycles spent in COBS decode and in the request crc32 check; the caller
	 * reads and zeroes them (STATS)
	 */
	uint64_t decode_cyc, crc_cyc;
};

/* blocks = EXT_CSD SEC_COUNT, or 0 if the card failed. A card of <= 128 MiB counts as
 * no card (same rule as the launcher's lib_ready()).
 */
void inst_init(struct inst *st, const struct inst_io *io, uint32_t blocks);

/* The write guard (CONTRACTS §6): n blocks at lba, all inside ONE of these windows:
 *   library   [lib_start, cap)          the 64 image slots, lib_start = cap - 64 MiB
 *   mod slots [area + 2048, lib_start)  the 15 mod slots, area = lib_start - 16 MiB (§9)
 *   song data [16384, area - 8192)      sp-1ll songs (§12)
 *   catalog   [8192, 8225), [8256, 8289) the two catalog copies' blocks (§12)
 *   sp-1ll    its 64-block app-store window (§11, inst_store_lba)
 * So never [0, 8192) (the old stock album start), the reserved [8225, 8256), [8289, 16384),
 * the guard [area - 8192, area), the engine's state/store blocks and every other app-store
 * window in [area, area + 2048), nothing past the card, no write across two windows. All in
 * 512-byte blocks. CAT_WRITE / CAT_COMMIT also refuse the active catalog copy (inst.c).
 */
bool inst_write_ok(uint32_t cap, uint32_t lba, uint32_t n);

/* First block of library slot i / of mod slot i / of sp-1ll's app-store window (0 = none). */
uint32_t inst_slot_lba(uint32_t cap, uint32_t slot);
uint32_t inst_mod_lba(uint32_t cap, uint32_t slot);
uint32_t inst_store_lba(uint32_t cap);

/* Feed one received byte. When it ends a frame (0x00), the frame is decoded and
 * handled and the COBS-encoded response (without its 0x00 delimiter) is written to out
 * (INST_OUT_MAX bytes); returns its length. Otherwise 0.
 */
size_t inst_rx(struct inst *st, uint8_t byte, uint8_t *out);
/* The same for n bytes of one frame at once, none of them 0x00 (the caller splits there). */
void inst_rx_bytes(struct inst *st, const uint8_t *p, size_t n);

/* One decoded request -> one decoded response (resp: INST_RESP_MAX bytes). */
size_t inst_handle(struct inst *st, const uint8_t *req, size_t n, uint8_t *resp);

/* Standard COBS. encode: out >= INST_COBS_MAX(n). decode: out >= n; SIZE_MAX on error. */
size_t inst_cobs_encode(const uint8_t *in, size_t n, uint8_t *out);
size_t inst_cobs_decode(const uint8_t *in, size_t n, uint8_t *out);

#endif /* INSTALLER_INST_H_ */
