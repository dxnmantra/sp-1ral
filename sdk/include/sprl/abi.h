/*
 * sp-1ral ABI v1: the numbers in docs/CONTRACTS.md. Change nothing here without a
 * new SPRL_ABI value. All integers little-endian.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_ABI_H_
#define SPRL_ABI_H_

#include <stddef.h>
#include <stdint.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPRL_ABI 1u

/* §1 internal flash map (nRF52840, 1 MB, 4 KB pages). 0x00000-0x20000 = TE bootloader. */
#define SPRL_LAUNCHER_ADDR 0x00020000u
#define SPRL_LAUNCHER_SIZE 0x00010000u
#define SPRL_APP_ADDR      0x00030000u
#define SPRL_APP_SIZE      0x000CD000u /* 0x30000-0xFD000 */
#define SPRL_SETTINGS_ADDR 0x000FD000u /* app settings page */
#define SPRL_LSTATE_ADDR   0x0002F000u /* last page of the launcher region */
/* 0xFF000-0x100000: reserved for the TE bootloader, written by nobody. */

/* §2 handoff block: last 256 B of RAM */
#define SPRL_HANDOFF_ADDR  0x2003FF00u
#define SPRL_HANDOFF_MAGIC 0x4C525053u /* "SPRL" */

#define SPRL_REQ_NONE      0u
#define SPRL_REQ_OPEN_MENU 1u
#define SPRL_REQ_BOOT_SLOT 2u

#define SPRL_SLOT_UNKNOWN  0xFFFFFFFFu

/* handoff boot_reason: the RESETREAS copy, plus this bit (not a RESETREAS bit) when the reset
 * was the SDK fatal handler's (GPREGRET2 = FAULT with SREQ). A launcher that sets it marks a
 * plain SREQ as an exit; an older launcher never sets it.
 */
#define SPRL_BOOT_FAULT    (1u << 31)

/* §2 primary channel: GPREGRET2 carries the request code. Honored by the
 * launcher only after a plain soft reset (RESETREAS = SREQ, nothing else but DIF). The
 * launcher clears its own codes after reading and leaves other values alone. GPREGRET
 * (index 0) is never written. Codes in use elsewhere, avoided here
 * [grep of the looper and chattock sources]: 0x3F 0x41 0x49 0x4D 0x53 0x6D
 * (looper WDT culprit), 0xA4-0xAA (chattock), 0xB0-0xB5 (chattock startup stamps),
 * 0x7E 0x1A (CircuitPython SP-1 port; 0x7E = high byte of its DFU magic 0x7EB3).
 */
#define SPRL_GPREGRET2_NONE      0x00u
#define SPRL_GPREGRET2_OPEN_MENU 0x5Au
/* BOOT_SLOT n in two ranges, around the chattock codes:
 *   n = 0..31  -> 0x80 + n        (0x80..0x9F)
 *   n = 32..63 -> 0xD0 + (n - 32) (0xD0..0xEF)
 * Encode/decode only through the two helpers below.
 */
#define SPRL_GPREGRET2_BOOT_SLOT    0x80u
#define SPRL_GPREGRET2_BOOT_SLOT_HI 0xD0u
#define SPRL_BOOT_SLOTS             64u

/* GPREGRET2 code for slot n (n < SPRL_BOOT_SLOTS) */
static inline uint8_t sprl_gpregret2_boot_slot(uint32_t n)
{
	return (uint8_t)(n < 32u ? SPRL_GPREGRET2_BOOT_SLOT + n
				 : SPRL_GPREGRET2_BOOT_SLOT_HI + (n - 32u));
}

/* Slot n of a BOOT_SLOT code, or -1 if g is not one */
static inline int sprl_gpregret2_slot(uint8_t g)
{
	if (g >= SPRL_GPREGRET2_BOOT_SLOT && g < SPRL_GPREGRET2_BOOT_SLOT + 32u) {
		return g - SPRL_GPREGRET2_BOOT_SLOT;
	}
	if (g >= SPRL_GPREGRET2_BOOT_SLOT_HI && g < SPRL_GPREGRET2_BOOT_SLOT_HI + 32u) {
		return 32 + (g - SPRL_GPREGRET2_BOOT_SLOT_HI);
	}
	return -1;
}
/* Launcher-internal, never written by apps:
 *  LAUNCH  "app slot checked, jump at the next reset" (launcher/src/fastpath.S)
 *  REFUSED written by the fast path when it refuses LAUNCH; main then opens the menu
 */
#define SPRL_GPREGRET2_LAUNCH    0x5Bu
#define SPRL_GPREGRET2_REFUSED   0x5Cu
/* Written by the SDK fatal error handler before its reboot: the launcher opens the menu
 * instead of relaunching a crashing app.
 */
#define SPRL_GPREGRET2_FAULT     0x5Du

struct sprl_handoff {
	uint32_t magic;       /* SPRL_HANDOFF_MAGIC */
	uint16_t abi;         /* SPRL_ABI */
	uint16_t size;        /* sizeof(struct sprl_handoff) */
	uint32_t request;     /* app->launcher: SPRL_REQ_* */
	uint32_t request_arg; /* slot index for BOOT_SLOT */
	uint32_t image_slot;  /* launcher->app: slot booted, SPRL_SLOT_UNKNOWN = unknown */
	uint32_t boot_reason; /* launcher->app: RESETREAS seen by the launcher */
	uint64_t volume_off;  /* launcher->app: private eMMC byte range; 0/0 in v1 */
	uint64_t volume_len;
	uint32_t boot_count;  /* launcher increments on every boot */
	uint8_t reserved[16];
	uint32_t crc32;       /* IEEE CRC-32 over bytes [0, 60) */
} __packed;

BUILD_ASSERT(sizeof(struct sprl_handoff) == 64);
BUILD_ASSERT(offsetof(struct sprl_handoff, request) == 8);
BUILD_ASSERT(offsetof(struct sprl_handoff, image_slot) == 16);
BUILD_ASSERT(offsetof(struct sprl_handoff, volume_off) == 24);
BUILD_ASSERT(offsetof(struct sprl_handoff, boot_count) == 40);
BUILD_ASSERT(offsetof(struct sprl_handoff, crc32) == 60);

/* §3 image file (.sprl) = 256-byte header + raw zephyr.bin */
#define SPRL_IMG_MAGIC     "SPRLIMG1"
#define SPRL_IMG_HDR_SIZE  256u

struct sprl_image_header {
	char magic[8];        /* SPRL_IMG_MAGIC, no NUL */
	uint16_t abi;
	uint16_t hdr_size;    /* SPRL_IMG_HDR_SIZE */
	uint32_t flags;       /* 0 */
	uint32_t load_addr;   /* SPRL_APP_ADDR; anything else is rejected */
	uint32_t image_size;  /* <= SPRL_APP_SIZE */
	uint8_t sha256[32];   /* of the image bytes */
	char name[32];        /* UTF-8, NUL-padded */
	char version[16];     /* NUL-padded */
	uint8_t led_icon;     /* bit0..3 = Track1..4, bit4..7 = Play1..4 */
	uint8_t reserved[147];
	uint32_t crc32;       /* over bytes [0, 252) */
} __packed;

BUILD_ASSERT(sizeof(struct sprl_image_header) == SPRL_IMG_HDR_SIZE);
BUILD_ASSERT(offsetof(struct sprl_image_header, abi) == 8);
BUILD_ASSERT(offsetof(struct sprl_image_header, flags) == 12);
BUILD_ASSERT(offsetof(struct sprl_image_header, load_addr) == 16);
BUILD_ASSERT(offsetof(struct sprl_image_header, image_size) == 20);
BUILD_ASSERT(offsetof(struct sprl_image_header, sha256) == 24);
BUILD_ASSERT(offsetof(struct sprl_image_header, name) == 56);
BUILD_ASSERT(offsetof(struct sprl_image_header, version) == 88);
BUILD_ASSERT(offsetof(struct sprl_image_header, led_icon) == 104);
BUILD_ASSERT(offsetof(struct sprl_image_header, crc32) == 252);

/* §3a app tag: 16 bytes at image offset 0x100, right after the 64-entry vector
 * table. Every SDK build links it (sdk/lib/sprl/tag.c) with image_size = crc32 = 0; the
 * post-build step (tools/sprl_pack.py seal) fills both. crc32 = crc32_ieee over image bytes
 * [0, image_size) with the crc32 field itself read as 0. The launcher boots nothing
 * without a valid tag.
 */
#define SPRL_TAG_OFF   0x100u
#define SPRL_TAG_MAGIC 0x4C525053u /* "SPRL"; size 16 tells it from handoff/lstate (64) */

struct sprl_app_tag {
	uint32_t magic;       /* SPRL_TAG_MAGIC */
	uint16_t abi;         /* SPRL_ABI */
	uint16_t size;        /* sizeof(struct sprl_app_tag) */
	uint32_t image_size;  /* bytes of the image (zephyr.bin); 0 = not sealed */
	uint32_t crc32;
} __packed;

BUILD_ASSERT(sizeof(struct sprl_app_tag) == 16);
BUILD_ASSERT(offsetof(struct sprl_app_tag, image_size) == 8);
BUILD_ASSERT(offsetof(struct sprl_app_tag, crc32) == 12);

/* §5 launcher state page, first 64 bytes */
#define SPRL_LSTATE_MAGIC 0x4C525053u /* "SPRL", same as SPRL_HANDOFF_MAGIC */
/* Both structs are 64 B with the same magic/abi/size header and crc over [0, 60), so the
 * lstate crc is XORed with this to keep one struct from ever validating as the other.
 */
#define SPRL_LSTATE_CRC_XOR 0x5A5A5A5Au

struct sprl_lstate {
	uint32_t magic;       /* SPRL_LSTATE_MAGIC */
	uint16_t abi;
	uint16_t size;
	uint32_t selected_slot;
	uint8_t app_sha256[32];
	uint32_t swap_count;
	uint32_t reserved[3];
	uint32_t crc32;       /* crc32_ieee over [0, 60) ^ SPRL_LSTATE_CRC_XOR */
} __packed;

BUILD_ASSERT(sizeof(struct sprl_lstate) == 64);
BUILD_ASSERT(offsetof(struct sprl_lstate, app_sha256) == 12);
BUILD_ASSERT(offsetof(struct sprl_lstate, swap_count) == 44);
BUILD_ASSERT(offsetof(struct sprl_lstate, crc32) == 60);

/* §9 mod file (.sprlmod) header, and the eMMC mod area below the image library:
 * area = capacity - 64 MiB - 16 MiB (in blocks); block area = engine state, area + 1 + i =
 * store of slot i, area + (i + 1) * 2048 = slot i (1 MiB). Writers: the engine (state and
 * store blocks), the installer (the slots).
 */
#define SPRL_MOD_MAGIC       "SPRLMOD1"
#define SPRL_MOD_API         1u
#define SPRL_MOD_HDR_SIZE    96u
#define SPRL_MOD_MAX         32768u /* whole file, header included */
#define SPRL_MOD_PERMS       0xFu   /* led, input, fader, store */
#define SPRL_MOD_SLOTS       15u
#define SPRL_MOD_AREA_BLOCKS (16u * 1024u * 1024u / 512u)
#define SPRL_MOD_SLOT_BLOCKS (1024u * 1024u / 512u)

struct sprl_mod_hdr {
	char magic[8];
	uint16_t api;
	uint16_t hdr_size;
	uint16_t perms;
	uint8_t icon;
	uint8_t reserved;
	uint32_t manifest_len;
	uint32_t body_len;
	uint8_t sha256[32];
	char name[32];
	uint32_t body_crc;
	uint32_t hdr_crc; /* crc32 of [0, 92) */
} __packed;

BUILD_ASSERT(sizeof(struct sprl_mod_hdr) == SPRL_MOD_HDR_SIZE);
BUILD_ASSERT(offsetof(struct sprl_mod_hdr, sha256) == 24);
BUILD_ASSERT(offsetof(struct sprl_mod_hdr, name) == 56);
BUILD_ASSERT(offsetof(struct sprl_mod_hdr, hdr_crc) == 92);

/* The header checks the engine and the installer share (the host's `sprl_mod.py check` also
 * parses the manifest and file table). crc = crc32 of the header's first 92 bytes.
 */
static inline int sprl_mod_hdr_ok(const struct sprl_mod_hdr *h, uint32_t crc)
{
	const char *magic = SPRL_MOD_MAGIC;

	for (int i = 0; i < 8; i++) {
		if (h->magic[i] != magic[i]) {
			return 0;
		}
	}
	return h->api == SPRL_MOD_API && h->hdr_size == SPRL_MOD_HDR_SIZE &&
	       !(h->perms & ~SPRL_MOD_PERMS) && !h->reserved && h->manifest_len < h->body_len &&
	       h->body_len <= SPRL_MOD_MAX - SPRL_MOD_HDR_SIZE && !h->name[31] &&
	       crc == h->hdr_crc;
}

#ifdef __cplusplus
}
#endif

#endif /* SPRL_ABI_H_ */
