/*
 * Launcher core: pure logic, no hardware access. Built into the launcher and into the
 * host test (launcher/tests/). Numbers come from docs/CONTRACTS.md via sprl/abi.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LAUNCHER_CORE_H_
#define LAUNCHER_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sprl/abi.h>

/* CONTRACTS §4: the library is the last 64 MiB of the eMMC user area, 64 slots of 1 MiB,
 * slot i at lib_start + i MiB. In 512-byte blocks:
 */
#define LK_BLOCK          512u
#define LK_LIB_BLOCKS     (64u * 1024u * 1024u / LK_BLOCK)
#define LK_SLOT_BLOCKS    (1024u * 1024u / LK_BLOCK)
#define LK_SLOTS          SPRL_BOOT_SLOTS /* 64, every slot has a GPREGRET2 code */
#define LK_PAGE           4096u /* nRF52840 flash page */
/* CONTRACTS §5: the lstate page is the last page of the launcher region (0x2F000). The
 * launcher image links into 0x20000-0x2F000 (boards/sp1.overlay, BUILD_ASSERTs in main.c).
 * 0xFE000 held foreign data before any launcher ran; the launcher never writes it.
 */
#define LK_LSTATE_ADDR    (SPRL_LAUNCHER_ADDR + SPRL_LAUNCHER_SIZE - LK_PAGE)

/* RAM the app's initial SP may point into (CONTRACTS §3). */
#define LK_RAM_START      0x20000000u

/* POWER.RESETREAS bits [hal_nordic mdk nrf52840_bitfields.h POWER_RESETREAS_*_Pos;
 * main.c BUILD_ASSERTs each one against the MDK]:
 */
#define LK_RR_RESETPIN    (1u << 0)
#define LK_RR_DOG         (1u << 1)  /* watchdog */
#define LK_RR_SREQ        (1u << 2)  /* soft reset */
#define LK_RR_LOCKUP      (1u << 3)  /* CPU lock-up */
#define LK_RR_OFF         (1u << 16) /* wake from SYSTEM_OFF by GPIO DETECT (Function) */
#define LK_RR_DIF         (1u << 18) /* wake from SYSTEM_OFF into debug interface mode */
#define LK_RR_VBUS        (1u << 20) /* wake from SYSTEM_OFF by VBUS rising (USB plug-in) */

uint32_t lk_crc32(const void *data, size_t len); /* IEEE, = Zephyr crc32_ieee() */
/* Streaming: lk_crc32_update(lk_crc32(a), b) == lk_crc32(a ++ b), like zlib.crc32(b, crc);
 * start with crc = 0.
 */
uint32_t lk_crc32_update(uint32_t crc, const void *data, size_t len);
/* The eMMC CRC7/CRC16 moved with the driver to the SDK (sdk/lib/sprl/emmc.c), which
 * uses Zephyr crc7_be() / crc16_itu_t(0, ...) (CRC-16/XMODEM, as sdhc_spi.c).
 */

/* SHA-256 (FIPS 180-4), streaming. */
struct lk_sha256 {
	uint32_t st[8];
	uint64_t len;
	uint8_t buf[64];
};
void lk_sha256_init(struct lk_sha256 *c);
void lk_sha256_update(struct lk_sha256 *c, const void *data, size_t len);
void lk_sha256_final(struct lk_sha256 *c, uint8_t out[32]);
void lk_sha256(const void *data, size_t len, uint8_t out[32]);

/* CONTRACTS §3 sanity check of a vector table at load_addr: SP in (0x20000000,
 * 0x2003FF00], reset handler Thumb and inside [load_addr, load_addr + size).
 */
bool lk_vectors_ok(const uint32_t vec[2], uint32_t load_addr, uint32_t size);

/* CONTRACTS §3 header: magic, abi, hdr_size, crc32, flags == 0, every reserved byte 0,
 * load_addr == 0x30000, 8 < image_size <= SPRL_APP_SIZE.
 */
bool lk_header_ok(const struct sprl_image_header *h);

/* CONTRACTS §5. Launcher-private use of the reserved words:
 *  reserved[0] = size of the image in the app slot (the contract has no size field),
 *  reserved[1] = LK_PENDING while an install is copying, 0 once it is verified.
 */
#define LK_LSTATE_SIZE(s)    ((s)->reserved[0])
#define LK_LSTATE_PENDING(s) ((s)->reserved[1])
#define LK_PENDING           0x444E4550u /* "PEND" */
bool lk_lstate_ok(const struct sprl_lstate *s);
void lk_lstate_seal(struct sprl_lstate *s); /* set magic/abi/size, fix crc */

/* App tag (CONTRACTS §3a) at app + SPRL_TAG_OFF: magic/abi/size right, image_size
 * in (SPRL_TAG_OFF + 16, SPRL_APP_SIZE], and the crc32 of the image bytes (crc field read
 * as 0) matches. Returns image_size, or 0 if any of that fails. feed (may be NULL) runs
 * per LK_PAGE of crc.
 */
uint32_t lk_tag_size(const uint8_t *app, void (*feed)(void));

/* The same tag rule, streamed over an image fed in order in any chunk sizes (eMMC slot
 * body: lk_install, installer COMMIT). Start from a zeroed struct, feed exactly image_size
 * bytes; ok = tag fields ok, tag image_size == image_size, crc of the fed bytes matches.
 */
struct lk_tag_chk {
	struct sprl_app_tag tag;
	uint32_t off, crc;
};
void lk_tag_chk_update(struct lk_tag_chk *c, const uint8_t *p, uint32_t n);
bool lk_tag_chk_ok(const struct lk_tag_chk *c, uint32_t image_size);

/* Boot check:
 *  - always: a valid app tag (full-image crc32, so flash corruption after an install and
 *    a half-erased page 0 are caught) and sane vectors inside its image_size.
 *  - lstate valid: also not PENDING (an unfinished install never jumps) and lstate size ==
 *    the tag's image_size (a stale record after a bundle flash -> menu until adopted).
 *  - lstate missing/invalid: the tag is enough (stock TE leftovers and garbage
 *    have none).
 * app = the 0x30000.. bytes (memory-mapped flash on target, a buffer in tests).
 */
bool lk_app_ok(const struct sprl_lstate *s, const uint8_t *app, void (*feed)(void));

/* "boot app slot as-is" (menu: Play held through the 3 s Function press):
 * adopt = trust the app tag. The app slot holds an image the launcher did not install
 * (bundle flash, debugger) and has no sha for: lstate size = the tag's image_size,
 * app_sha256 = 0, selected_slot = SPRL_SLOT_UNKNOWN, swap_count kept. Only if the slot
 * passes lk_app_ok(NULL, ...) (valid tag + vectors): 0, -ENOENT (nothing written),
 * -EIO (lstate write/readback).
 */
struct lk_io;
int lk_adopt(const struct lk_io *io);

/* Only the app slot (0x30000-0xFD000) and the lstate page (0x2F000) may be
 * erased/written. The TE bootloader, the launcher code, app settings, 0xFE000 and the
 * reserved 0xFF000 are refused.
 */
bool lk_flash_range_ok(uint32_t addr, uint32_t len);

/* Install = copy library slot -> app slot (CONTRACTS §5). Hardware behind io:
 * memory-mapped flash on target, RAM fakes in launcher/tests.
 */
struct lk_io {
	const uint8_t *(*map)(uint32_t addr); /* read internal flash */
	int (*erase)(uint32_t addr);          /* erase the LK_PAGE at addr */
	int (*write)(uint32_t addr, const void *data, uint32_t len);
	int (*read)(uint32_t lba, uint8_t *buf, uint32_t n); /* n eMMC blocks */
	void (*feed)(void);                   /* WDT, called per page */
	/* May be NULL. lk_install: after each page of its three passes (hash the eMMC
	 * image, copy, hash the flash), done 1..total, total = 3 x pages; done == total
	 * once the flash is verified (the already-installed path jumps to the last pass).
	 */
	void (*progress)(uint32_t done, uint32_t total);
};
#define LK_IO_BUF (9u * LK_BLOCK) /* one flash page + the 256 B header offset */

/* 0 = the app slot holds slot's image (verified) and lstate says so.
 * -ENOENT bad header, -EBADMSG library image doesn't match its sha (app untouched) or
 * the flash copy doesn't, -ENOEXEC image has no valid app tag (app untouched), -EIO
 * read/write/readback error. Order:
 *  1. hash (sha256 + tag crc32) the slot image from the eMMC; mismatch -> stop, nothing
 *     written
 *  2. lstate = target sha + size + PENDING (read back)
 *  3. erase page 0; pages 1..N-1; page 0 bytes 8.., then its 2 vector words; read back
 *  4. sha of the flash == header sha
 *  5. lstate PENDING cleared (read back)
 * A cut before 2 completes leaves the old app; between 2 and 5, PENDING (-> menu);
 * during 5, no lstate + a verified image.
 */
int lk_install(const struct lk_io *io, uint32_t slot, uint32_t slot_lba, uint8_t *buf);
/* lk_install's error -> the status error code shown on the LEDs (sprl/status.h, CONTRACTS
 * §13): -EIO 1, -ENOENT 2, -EBADMSG 3, -ENOEXEC 4, anything else 1.
 */
uint32_t lk_err_code(int err);

/* Boot decision (CONTRACTS §2/§5). */
enum lk_action {
	LK_BOOT_APP,     /* boot what is in the app slot */
	LK_INSTALL_SLOT, /* copy library slot *slot into the app slot, then boot it */
	LK_MENU,
	LK_MENU_SAFE,    /* menu after a crash/refused launch: idle timeout powers off */
	LK_CHARGE,       /* woken by USB only: back to SYSTEM_OFF, don't boot anything */
};

struct lk_inputs {
	uint32_t resetreas;    /* RESETREAS as seen at launcher start */
	uint8_t gpregret2;     /* GPREGRET2 as seen at launcher start */
	bool ram_valid;        /* best-effort RAM handoff block passed its checks */
	uint32_t ram_request;  /* SPRL_REQ_* from the RAM block */
	uint32_t ram_arg;
	bool menu_combo;       /* Function + Play held at power-on */
	bool app_ok;           /* lk_app_ok() */
};

enum lk_action lk_decide(const struct lk_inputs *in, uint32_t *slot);

/* Menu cursor, paged. sel = absolute library slot 0..63; page = sel / 8 shows on
 * the 8 LEDs: in-page index 0-3 = Track1-4 (left to right), 4-7 = Play1-4 (top to bottom),
 * page p on LED p the same way (pages 5-8 = Play1-4 top down). Track n picks the column, Play
 * flips the row, NEXT/PREV (rocker FF/RW) move one page and keep the in-page position, so
 * NEXT then PREV comes back to the same slot. Pages wrap (63 -> NEXT -> 7, 0 -> PREV -> 56).
 * Empty pages are reachable like any other; whether a slot can be installed is main's
 * valid mask, not the cursor's business.
 */
#define LK_PAGE_SLOTS 8u
#define LK_PAGES      (LK_SLOTS / LK_PAGE_SLOTS)
enum lk_mkey { LK_MK_TRACK1, LK_MK_TRACK2, LK_MK_TRACK3, LK_MK_TRACK4, LK_MK_PLAY,
	       LK_MK_NEXT, LK_MK_PREV };
uint32_t lk_menu_key(uint32_t sel, enum lk_mkey k);
/* Cursor at menu entry: lstate's selected_slot if the lstate is valid and the slot is in
 * the library, else 0 (no lstate, ADOPTED = SPRL_SLOT_UNKNOWN).
 */
uint32_t lk_menu_start(const struct sprl_lstate *s);

/* Page indicator: the LED at the page's position breathes from lo up to hi and back once
 * per LK_BREATH_MS (smoothstep on a triangle: no kink at either end). ms = any free-running
 * millisecond clock; lo at ms = 0 (mod period), hi at half the period.
 */
#define LK_BREATH_MS 2400u
uint32_t lk_breath(uint32_t ms, uint32_t lo, uint32_t hi);

/* GPREGRET2 values the launcher owns; main clears only these (other firmwares' codes
 * are theirs to read).
 */
bool lk_gpregret2_ours(uint8_t g);

/* The handoff's boot_reason: RESETREAS, plus SPRL_BOOT_FAULT after the SDK fatal handler's reset. */
uint32_t lk_boot_reason(const struct lk_inputs *in);

#endif /* LAUNCHER_CORE_H_ */
