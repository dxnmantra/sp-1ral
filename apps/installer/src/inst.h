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
#include "core.h"

#define INST_VERSION  "0.4.0"
#define INST_PROTO    3u /* 2: + STATUS (0x08); 3: + MOD_LIST/WRITE/COMMIT/ERASE (0x09-0x0C) */
#define INST_MAX_DATA 4096u                    /* WRITE payload, bytes */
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
};

#define INST_STATUS_LEN   20u /* STATUS response payload */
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
			     * fails the mod check, or the body crc32 isn't the header's */
	INST_E_SHA = 8,     /* (MOD_)COMMIT: body on the eMMC doesn't hash to the header sha256 */
	INST_E_EMPTY = 9,   /* BOOT: slot has no valid header */
	INST_E_TAG = 10,    /* COMMIT: image has no valid app tag (CONTRACTS §3a) */
};

/* Packet = 4-byte head + payload + crc32. Largest: LIST response, 64 x (1 + 256). */
#define INST_REQ_MAX  (4u + 8u + INST_MAX_DATA + 4u)
#define INST_RESP_MAX (4u + LK_SLOTS * (1u + SPRL_IMG_HDR_SIZE) + 4u)
#define INST_COBS_MAX(n) ((n) + (n) / 254u + 2u)
#define INST_OUT_MAX  INST_COBS_MAX(INST_RESP_MAX) /* encoded response buffer */

struct inst_io {
	int (*read)(uint32_t lba, uint8_t *buf, uint32_t n);        /* n 512-byte blocks */
	int (*write)(uint32_t lba, const uint8_t *buf, uint32_t n); /* only via the guard */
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
};

/* blocks = EXT_CSD SEC_COUNT, or 0 if the card failed. A card of <= 128 MiB counts as
 * no card (same rule as the launcher's lib_ready()).
 */
void inst_init(struct inst *st, const struct inst_io *io, uint32_t blocks);

/* The write guard (CONTRACTS §6): n blocks at lba, all inside ONE of two windows:
 *   library   [lib_start, cap)          the 64 image slots, lib_start = cap - 64 MiB
 *   mod slots [area + 2048, lib_start)  the 15 mod slots, area = lib_start - 16 MiB (§9)
 * So never the engine's state/store blocks [area, area + 16), nothing below them, nothing
 * past the card, no write across the two. All in 512-byte blocks.
 */
bool inst_write_ok(uint32_t cap, uint32_t lba, uint32_t n);

/* First block of library slot i / of mod slot i. */
uint32_t inst_slot_lba(uint32_t cap, uint32_t slot);
uint32_t inst_mod_lba(uint32_t cap, uint32_t slot);

/* Feed one received byte. When it ends a frame (0x00), the frame is decoded and
 * handled and the COBS-encoded response (without its 0x00 delimiter) is written to out
 * (INST_OUT_MAX bytes); returns its length. Otherwise 0.
 */
size_t inst_rx(struct inst *st, uint8_t byte, uint8_t *out);

/* One decoded request -> one decoded response (resp: INST_RESP_MAX bytes). */
size_t inst_handle(struct inst *st, const uint8_t *req, size_t n, uint8_t *resp);

/* Standard COBS. encode: out >= INST_COBS_MAX(n). decode: out >= n; SIZE_MAX on error. */
size_t inst_cobs_encode(const uint8_t *in, size_t n, uint8_t *out);
size_t inst_cobs_decode(const uint8_t *in, size_t n, uint8_t *out);

#endif /* INSTALLER_INST_H_ */
